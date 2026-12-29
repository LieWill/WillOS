#include "txn_internal.h"

void txn_apply(txn_slot_t *slot) {
    slot->txn->digest_valid=false;
    slot->txn->entries[slot->page] = slot->next;
    slot->record.state = WILL_TXN_COMMITTED;
}

void txn_cancel_links(txn_slot_t *slot) {
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        will_wcp_cancel(slot->txn->net, slot->links[id].ticket);
}

static void notified(will_wcp_status_t result, void *ctx) {
    txn_link_t *link = ctx;
    link->ticket = 0;
    if (result != WILL_WCP_OK && result != WILL_WCP_CANCELLED)
        will_member_resync(link->slot->txn->members, link->peer);
}

void txn_decide(txn_slot_t *slot, bool commit) {
    if (commit) {
        txn_decide_batch(&slot, 1);
        return;
    }
    will_txn_t *txn = slot->txn;
    txn_cancel_links(slot);
    slot->record.state = WILL_TXN_ABORTED;
    if (txn->storage_failed) {
        slot->record.state = WILL_TXN_PREPARING;
        return;
    }
    txn_publish_decision(slot);
}

/* A round may already have multiple independent pages fully prepared. Apply
 * tentative entries together, persist one atomic WAL group, and only then
 * publish any of those decisions. No additional batching delay is introduced. */
void txn_decide_batch(txn_slot_t **slots, unsigned count) {
    if (!count)
        return;
    will_txn_t *txn = slots[0]->txn;
    uint8_t pages[WILL_TXN_MAX_IN_FLIGHT];
    will_resource_t previous[WILL_TXN_MAX_IN_FLIGHT];
    for (unsigned i = 0; i < count; ++i) {
        txn_slot_t *slot = slots[i];
        txn_cancel_links(slot);
        slot->prepare_pending = 0;
        pages[i] = slot->page;
        previous[i] = txn->entries[slot->page];
        txn_apply(slot);
    }
    if (!txn_save_batch(txn, pages, previous, count)) {
        for (unsigned i = 0; i < count; ++i) {
            txn->entries[pages[i]] = previous[i];
            slots[i]->record.state = txn->storage_failed
                ? WILL_TXN_PREPARING : WILL_TXN_ABORTED;
        }
        /* A possibly durable group must remain fenced in its entirety. */
        if (txn->storage_failed)
            return;
    } else if (txn->config.save || txn->use_store) {
        ++txn->saves;
    }
    for (unsigned i = 0; i < count; ++i)
        txn_publish_decision(slots[i]);
}

void txn_publish_decision(txn_slot_t *slot) {
    will_txn_t *txn = slot->txn;
    slot->prepare_pending = 0;
    slot->notify_pending = slot->voters & ~will_member_bit(txn->local);
    uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
    slot->notify_deadline = now > UINT64_MAX - 1500 ? UINT64_MAX : now + 1500;
    txn->fanout_retry = 0;
    if (slot->record.state == WILL_TXN_COMMITTED)
        for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
            if (!(slot->voters & will_member_bit(id)) &&
                (txn->config.roster & will_member_bit(id)))
                will_member_resync(txn->members, id);
    txn_finish(slot);
}

will_wcp_status_t txn_send_notification(txn_slot_t *slot, uint8_t id) {
    will_txn_t *txn = slot->txn;
    uint8_t data[10];
    will_wcp_write_le(data, slot->record.version, 4);
    bool committed = slot->record.state == WILL_TXN_COMMITTED;
    if (committed) {
        data[4] = slot->record.requester;
        will_wcp_write_le(data + 5, slot->record.request_id, 4);
        data[9] = slot->page;
    } else
        data[4] = slot->page;
    const will_wcp_options_t options = {WILL_WCP_P0, true, slot->record.sequence};
    will_wcp_type_t type = committed ? WILL_WCP_COMMIT : WILL_WCP_ABORT;
    txn_link_t *link = &slot->links[id];
    *link = (txn_link_t){.slot = slot, .peer = id};
    return will_wcp_send_prefixed_until(txn->net, id, type, NULL, 0,
        data, committed ? 10 : 5, &options, slot->notify_deadline,
        notified, link, &link->ticket);
}
