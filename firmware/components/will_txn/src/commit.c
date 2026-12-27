#include "txn_internal.h"

void txn_apply(txn_slot_t *slot) {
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
    will_txn_t *txn = slot->txn;
    txn_cancel_links(slot);
    slot->record.state = WILL_TXN_ABORTED;
    if (commit) {
        will_resource_t previous = txn->entries[slot->page];
        txn_apply(slot);
        if (!txn_save(txn, slot->page, previous)) {
            txn->entries[slot->page] = previous;
            slot->record.state = WILL_TXN_ABORTED;
        } else if (txn->config.save || txn->use_store)
            ++txn->saves;
    }
    if (txn->storage_failed) {
        /* The WAL may already contain the change. Keep the page fenced
         * until the caller replaces this failed service and replays storage. */
        slot->record.state = WILL_TXN_PREPARING;
        return;
    }
    txn_finish(slot);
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
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        if (id == txn->local)
            continue;
        if (!(slot->voters & will_member_bit(id))) {
            if (committed && (txn->config.roster & will_member_bit(id)))
                will_member_resync(txn->members, id);
            continue;
        }
        txn_link_t *link = &slot->links[id];
        *link = (txn_link_t){.slot = slot, .peer = id};
        if (will_wcp_send(txn->net, id, type, data, committed ? 10 : 5, &options,
                          notified, link, &link->ticket) != WILL_WCP_OK)
            will_member_resync(txn->members, id);
    }
}
