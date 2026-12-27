#include "txn_internal.h"

static void sent(will_wcp_status_t result, void *ctx) {
    txn_link_t *link = ctx;
    link->ticket = 0;
    if (result != WILL_WCP_OK && result != WILL_WCP_CANCELLED &&
        !(link->slot->votes & will_member_bit(link->peer)))
        link->slot->failed = true;
}

will_wcp_status_t will_txn_begin(will_txn_t *txn, uint8_t page,
                                 uint8_t owner, uint32_t expected,
                                 uint32_t timeout) {
    return will_txn_change(txn, page, owner, expected, 0, 0, timeout);
}

will_wcp_status_t will_txn_change(will_txn_t *txn, uint8_t page,
                                  uint8_t owner, uint32_t expected,
                                  uint32_t ownership, uint32_t bytes,
                                  uint32_t timeout) {
    return will_txn_request(txn, page, owner, expected, ownership, bytes,
                            timeout, 0, 0);
}

will_wcp_status_t will_txn_request(will_txn_t *txn, uint8_t page,
    uint8_t owner, uint32_t expected, uint32_t ownership, uint32_t bytes,
    uint32_t timeout, uint8_t requester, uint32_t request_id) {
    if (!txn || !timeout || page >= WILL_TXN_RESOURCES)
        return WILL_WCP_INVALID;
    uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
    if (timeout > UINT64_MAX - now)
        return WILL_WCP_INVALID;
    const will_member_view_t *view = will_txn_view(txn);
    if (txn->local != view->leader.leader_id)
        return WILL_WCP_REJECTED;
    uint8_t voters = txn_voters(txn);
    uint8_t required = will_member_bit(txn->local) | will_member_bit(requester) |
                       will_member_bit(owner) | will_member_bit(txn->entries[page].owner);
    if ((voters & required) != required)
        return WILL_WCP_OFFLINE;
    txn_slot_t *slot = txn_slot(txn, page);
    if (!slot || txn->sequence == UINT32_MAX)
        return WILL_WCP_BUSY;
    will_resource_t next;
    if (!txn_plan(txn, page, owner, expected, ownership, bytes, &next))
        return WILL_WCP_REJECTED;
    *slot = (txn_slot_t){.txn = txn,
                         .page = page,
                         .next = next,
                         .record = {++txn->sequence, view->version, request_id,
                                    requester, WILL_TXN_PREPARING},
                         .voters = voters,
                         .votes = will_member_bit(txn->local),
                         .deadline = now + timeout};
    if (!txn_stage(slot)) {
        slot->record.state = WILL_TXN_ABORTED;
        txn_finish(slot);
        return WILL_WCP_REJECTED;
    }
    uint8_t data[27];
    will_wcp_write_le(data, view->version, 4);
    will_wcp_write_le(data + 4, expected, 4);
    data[8] = page;
    data[9] = owner;
    will_wcp_write_le(data + 10, ownership, 4);
    will_wcp_write_le(data + 14, bytes, 4);
    will_wcp_write_le(data + 18, timeout, 4);
    data[22] = requester;
    will_wcp_write_le(data + 23, request_id, 4);
    const will_wcp_options_t options = {WILL_WCP_P0, true, slot->record.sequence};
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        if (id == txn->local || !(voters & will_member_bit(id)))
            continue;
        txn_link_t *link = &slot->links[id];
        *link = (txn_link_t){.slot = slot, .peer = id};
        will_wcp_status_t result =
            will_wcp_send(txn->net, id, WILL_WCP_PREPARE, data, sizeof(data),
                          &options, sent, link, &link->ticket);
        if (result != WILL_WCP_OK) {
            txn_decide(slot, false);
            return result;
        }
    }
    return WILL_WCP_OK;
}

bool txn_prepare(will_txn_t *txn, const will_wcp_message_t *msg) {
    if (msg->length != 27 || msg->transaction <= txn->snapshot_sequence)
        return false;
    uint8_t page = msg->data[8], owner = msg->data[9];
    if (page >= WILL_TXN_RESOURCES ||
        msg->transaction <= txn->records[page].sequence)
        return false;
    uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
    uint32_t expected = will_wcp_read_le(msg->data + 4, 4);
    uint32_t timeout = will_wcp_read_le(msg->data + 18, 4);
    will_resource_t next;
    if (!timeout || UINT64_MAX - now < timeout ||
        !txn_plan(txn, page, owner, expected, will_wcp_read_le(msg->data + 10, 4),
                  will_wcp_read_le(msg->data + 14, 4), &next))
        return false;
    uint8_t requester = msg->data[22];
    uint32_t request_id = will_wcp_read_le(msg->data + 23, 4);
    uint32_t version = will_txn_view(txn)->version;
    txn_slot_t *slot = txn_by_sequence(txn, msg->transaction);
    if (slot) {
        if (slot->page != page || slot->record.state != WILL_TXN_PREPARING ||
            slot->record.version != version || slot->record.requester != requester ||
            slot->record.request_id != request_id || slot->next.owner != next.owner ||
            slot->next.bytes != next.bytes || slot->next.generation != next.generation ||
            slot->next.ownership != next.ownership)
            return false;
    } else {
        slot = txn_slot(txn, page);
        if (!slot)
            return false;
        if (txn->sequence < msg->transaction)
            txn->sequence = msg->transaction;
        *slot = (txn_slot_t){.txn = txn,
                             .page = page,
                             .next = next,
                             .record = {msg->transaction, version, request_id, requester,
                                        WILL_TXN_PREPARING},
                             .deadline = now + timeout};
        if (!txn_stage(slot)) {
            slot->record.state = WILL_TXN_ABORTED;
            txn_finish(slot);
            return false;
        }
    }
    const will_wcp_options_t options = {WILL_WCP_P0, true, msg->transaction};
    if (will_wcp_send(txn->net, msg->peer, WILL_WCP_VOTE, msg->data, 4,
                      &options, NULL, NULL, NULL) != WILL_WCP_OK)
        return false;
    will_wcp_response_queued(txn->net);
    return true;
}

bool txn_vote(will_txn_t *txn, const will_wcp_message_t *msg) {
    txn_slot_t *slot = txn_by_sequence(txn, msg->transaction);
    uint8_t peer = will_member_bit(msg->peer);
    if (msg->length != 4 || !slot || slot->record.state != WILL_TXN_PREPARING ||
        slot->record.version != will_txn_view(txn)->version || !(slot->voters & peer))
        return false;
    slot->votes |= peer;
    will_wcp_confirm(txn->net, slot->links[msg->peer].ticket);
    return true;
}
