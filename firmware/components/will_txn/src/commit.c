#include "txn_internal.h"

void txn_apply(will_txn_t *txn) {
    txn->entries[txn->resource] = txn->next;
    txn->state = WILL_TXN_COMMITTED;
}
static void notified(will_wcp_status_t result, void *ctx) {
    txn_link_t *link = ctx;
    link->ticket = 0;
    if (result != WILL_WCP_OK)
        will_member_resync(link->txn->members, link->peer);
}
void txn_decide(will_txn_t *txn, bool commit) {
    txn_cancel_links(txn);
    txn->state = WILL_TXN_ABORTED;
    if (commit) {
        will_resource_t previous = txn->entries[txn->resource];
        txn_apply(txn);
        if (!txn_save(txn)) {
            txn->entries[txn->resource] = previous;
            txn->state = WILL_TXN_ABORTED;
        } else if (txn->config.save || txn->store)
            ++txn->saves;
    }
    txn_finish(txn);
    uint8_t data[9];
    data[4] = txn->requester;
    will_wcp_write_le(data + 5, txn->request_id, 4);
    will_wcp_write_le(data, txn->version, 4);
    will_wcp_type_t type =
        txn->state == WILL_TXN_COMMITTED ? WILL_WCP_COMMIT : WILL_WCP_ABORT;
    will_wcp_options_t options = {.priority = WILL_WCP_P0,
                                  .reliable = true,
                                  .transaction = txn->sequence};
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        if (id == txn->local || !(txn->config.roster & will_member_bit(id)))
            continue;
        txn_link_t *link = &txn->links[id];
        *link = (txn_link_t){.txn = txn, .peer = id};
        if (will_wcp_send(txn->net, id, type, data, type == WILL_WCP_COMMIT ? 9 : 4, &options,
                          notified, link, &link->ticket) != WILL_WCP_OK)
            will_member_resync(txn->members, id);
    }
}
