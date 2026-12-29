#include "txn_internal.h"

static void sent(will_wcp_status_t result, void *ctx) {
    txn_link_t *link = ctx;
    link->ticket = 0;
    if (result != WILL_WCP_OK && result != WILL_WCP_CANCELLED &&
        !(link->slot->votes & will_member_bit(link->peer)))
        link->slot->failed = true;
}

will_wcp_status_t will_txn_begin(will_txn_t *txn, will_page_id_t page,
                                 uint8_t owner, uint32_t expected,
                                 uint32_t timeout) {
    return will_txn_change(txn, page, owner, expected, 0, 0, timeout);
}

will_wcp_status_t will_txn_change(will_txn_t *txn, will_page_id_t page,
                                  uint8_t owner, uint32_t expected,
                                  uint32_t ownership, uint32_t bytes,
                                  uint32_t timeout) {
    return will_txn_request(txn, page, owner, expected, ownership, bytes,
                            timeout, 0, 0);
}

will_wcp_status_t will_txn_request(will_txn_t *txn, will_page_id_t page,
    uint8_t owner, uint32_t expected, uint32_t ownership, uint32_t bytes,
    uint32_t timeout, uint8_t requester, uint32_t request_id) {
    if (!txn || !timeout || !will_txn_page_valid(page))
        return WILL_WCP_INVALID;
    uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
    if (timeout > UINT64_MAX - now)
        return WILL_WCP_INVALID;
    const will_member_view_t *view = will_txn_view(txn);
    if (txn->local != view->leader.leader_id)
        return WILL_WCP_REJECTED;
    will_node_mask_t voters = txn_voters(txn);
    will_node_mask_t required = will_member_bit(txn->local) | will_member_bit(requester) |
                       will_member_bit(owner) | will_member_bit(txn->entries[page].owner);
    if (will_txn_peer_pages(txn) && voters != view->roster)
        return WILL_WCP_OFFLINE; /* alloc/free consult all possible surviving tokens */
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
                         .direct = txn->direct_capable && bytes && owner &&
                                   txn->entries[page].owner &&
                                   txn->entries[page].owner != txn->local,
                         .voters = voters,
                         .votes = will_member_bit(txn->local),
                         .deadline = now + timeout};
    if (!txn_stage(slot)) {
        slot->record.state = WILL_TXN_ABORTED;
        txn_finish(slot);
        return WILL_WCP_REJECTED;
    }
    uint8_t *data = slot->prepare_body;
    will_wcp_write_le(data, view->version, 4);
    will_wcp_write_le(data + 4, expected, 4);
    data[8] = page;
    data[9] = owner | (slot->direct ? TXN_DIRECT : 0);
    will_wcp_write_le(data + 10, ownership, 4);
    will_wcp_write_le(data + 14, bytes, 4);
    will_wcp_write_le(data + 18, timeout, 4);
    data[22] = requester;
    will_wcp_write_le(data + 23, request_id, 4);
    slot->prepare_pending = voters & ~will_member_bit(txn->local);
    txn->fanout_retry = 0;
    return WILL_WCP_OK;
}

/* Only the authenticated new owner can offer its preallocated pool page.
 * Carry PREPARE with the complete copy instead of waiting a round trip for
 * the vote. The normal voter and READY gates still govern commit. */
will_wcp_status_t will_txn_staged_request(will_txn_t *txn, will_page_id_t page,
    uint8_t owner, uint32_t expected, uint32_t ownership, uint32_t bytes,
    uint32_t timeout, uint8_t requester, uint32_t request_id) {
    will_wcp_peer_limits_t limits;
    if (!txn || !txn->direct_capable || !will_txn_page_valid(page) ||
        !request_id || !owner || owner != requester || owner == txn->local ||
        txn->entries[page].owner != txn->local || !bytes || bytes > 4096 ||
        !will_wcp_peer_limits(txn->net, owner, &limits) || !limits.secure ||
        bytes + WILL_TXN_PREPARE_BYTES + 20 > limits.max_message)
        return WILL_WCP_REJECTED;
    will_wcp_status_t rc = will_txn_request(txn, page, owner, expected, ownership,
                                            bytes, timeout, requester, request_id);
    if (rc == WILL_WCP_OK) {
        txn_slot_t *s = txn_by_sequence(txn, txn->sequence);
        s->combined = true;
        s->prepare_pending &= ~will_member_bit(owner);
    }
    return rc;
}

bool will_txn_combined(will_txn_t *txn, uint32_t sequence, uint8_t *body) {
    const txn_slot_t *slot = txn_by_sequence(txn, sequence);
    if (!slot || !slot->combined || slot->record.state != WILL_TXN_PREPARING)
        return false;
    if (body) {
        uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
        if (now >= slot->deadline)
            return false;
        memcpy(body, slot->prepare_body, WILL_TXN_PREPARE_BYTES);
        will_wcp_write_le(body + 18, slot->deadline - now, 4);
    }
    return true;
}

bool will_txn_receive_prepare(will_txn_t *txn, const will_wcp_message_t *msg) {
    return msg->length == WILL_TXN_PREPARE_BYTES && msg->transaction &&
           txn->direct_capable && txn->store_ready && !txn->storage_failed &&
           txn->local != txn->config.master && msg->peer == txn->config.master &&
           will_member_ready(txn->members) &&
           will_member_matches(txn->members, msg->peer, will_wcp_read_le(msg->data, 4)) &&
           txn_prepare_deferred(txn, msg);
}

will_wcp_status_t txn_send_prepare(txn_slot_t *slot, uint8_t id) {
    will_txn_t *txn = slot->txn;
    uint64_t now = txn->now;
    if (now >= slot->deadline)
        return WILL_WCP_TIMEOUT;
    will_wcp_write_le(slot->prepare_body + 18, slot->deadline - now, 4);
    const will_wcp_options_t options = {WILL_WCP_P0, true, slot->record.sequence};
    txn_link_t *link = &slot->links[id];
    *link = (txn_link_t){.slot = slot, .peer = id};
    return will_wcp_send_prefixed_until(txn->net, id, WILL_WCP_PREPARE, NULL, 0,
        slot->prepare_body, sizeof(slot->prepare_body), &options,
        slot->deadline, sent, link, &link->ticket);
}

will_wcp_status_t txn_send_vote(txn_slot_t *slot) {
    uint8_t data[4];
    will_wcp_write_le(data, slot->record.version, 4);
    const will_wcp_options_t options = {WILL_WCP_P0, true, slot->record.sequence};
    return will_wcp_send_prefixed_until(slot->txn->net, slot->txn->config.master,
        WILL_WCP_VOTE, NULL, 0, data, sizeof(data), &options, slot->deadline,
        NULL, NULL, NULL);
}

static bool prepare(will_txn_t *txn, const will_wcp_message_t *msg, bool defer) {
    if (msg->length != 27 || msg->transaction <= txn->snapshot_sequence)
        return false;
    uint8_t page = msg->data[8], owner = msg->data[9] & ~TXN_DIRECT;
    bool direct = (msg->data[9] & TXN_DIRECT) != 0;
    if (!will_txn_page_valid(page) ||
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
    if (direct && (!txn->direct_capable || !owner || !next.bytes ||
                   !txn->entries[page].owner || txn->entries[page].owner == txn->config.master))
        return false;
    uint8_t requester = msg->data[22];
    uint32_t request_id = will_wcp_read_le(msg->data + 23, 4);
    uint32_t version = will_txn_view(txn)->version;
    txn_slot_t *slot = txn_by_sequence(txn, msg->transaction);
    if (slot) {
        if (slot->direct != direct || slot->page != page || slot->record.state != WILL_TXN_PREPARING ||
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
                             .direct = direct,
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
    if (defer) {
        slot->vote_pending = true;
        txn->fanout_retry = 0;
        return true;
    }
    will_wcp_status_t status = txn_send_vote(slot);
    if (status == WILL_WCP_BUSY) {
        slot->vote_pending = true;
        txn->fanout_retry = 0;
    } else if (status != WILL_WCP_OK)
        return false;
    else {
        slot->vote_pending = false;
        will_wcp_response_queued(txn->net);
    }
    return true;
}

bool txn_prepare(will_txn_t *txn, const will_wcp_message_t *msg) {
    return prepare(txn, msg, false);
}

bool txn_prepare_deferred(will_txn_t *txn, const will_wcp_message_t *msg) {
    return prepare(txn, msg, true);
}

bool txn_vote(will_txn_t *txn, const will_wcp_message_t *msg) {
    txn_slot_t *slot = txn_by_sequence(txn, msg->transaction);
    will_node_mask_t peer = will_member_bit(msg->peer);
    if (msg->length != 4 || !slot || slot->record.state != WILL_TXN_PREPARING ||
        slot->record.version != will_txn_view(txn)->version || !(slot->voters & peer) ||
        (slot->prepare_pending & peer))
        return false;
    if (slot->direct && slot->next.owner == msg->peer)
        txn->fanout_retry = 0; /* Open the prepared-source gate immediately. */
    slot->votes |= peer;
    will_wcp_confirm(txn->net, slot->links[msg->peer].ticket);
    return true;
}
