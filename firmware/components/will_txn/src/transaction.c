#include "txn_internal.h"

static const will_wcp_type_t types[] = {WILL_WCP_PREPARE, WILL_WCP_VOTE,
                                        WILL_WCP_COMMIT, WILL_WCP_ABORT};
static bool receive(will_wcp_t *net, const will_wcp_message_t *msg, void *ctx) {
    (void)net;
    will_txn_t *txn = ctx;
    if (!msg->transaction || msg->length < 4)
        return false;
    uint32_t version = will_wcp_read_le(msg->data, 4);
    if (!will_member_matches(txn->members, msg->peer, version))
        return false;
    if (txn->local == txn->config.master)
        return msg->type == WILL_WCP_VOTE && txn_vote(txn, msg);
    if (msg->peer != txn->config.master || !will_member_ready(txn->members))
        return false;
    if (msg->type == WILL_WCP_PREPARE)
        return txn_prepare(txn, msg);
    if (msg->length != (msg->type == WILL_WCP_COMMIT ? 9 : 4) || msg->transaction < txn->sequence)
        return false;
    if (msg->type == WILL_WCP_ABORT) {
        if (msg->transaction == txn->sequence &&
            txn->state == WILL_TXN_COMMITTED)
            return false;
        txn->sequence = msg->transaction;
        txn->state = WILL_TXN_ABORTED;
        txn_finish(txn);
        return true;
    }
    if (msg->type != WILL_WCP_COMMIT || msg->transaction != txn->sequence ||
        txn->version != version)
        return false;
    if (txn->state == WILL_TXN_PREPARING) {
        if (txn->requester != msg->data[4] ||
            txn->request_id != will_wcp_read_le(msg->data + 5, 4))
            return false;
        txn_apply(txn);
        txn_finish(txn);
    }
    return txn->state == WILL_TXN_COMMITTED;
}
static void changed(void *ctx, const will_member_view_t *view) {
    will_txn_t *txn = ctx;
    if (txn->config.changed)
        txn->config.changed(txn->config.ctx, view);
}
will_txn_t *txn_create(will_wcp_t *net, const will_txn_config_t *config,
                       const txn_store_t *store) {
    if (!config || !net || !!config->load != !!config->save)
        return NULL;
    will_txn_t *txn = calloc(1, sizeof(*txn));
    if (!txn)
        return NULL;
    txn->config = *config;
    txn->net = net;
    txn->local = will_wcp_local_id(net);
    txn->store = store;
    txn->layout[1] = TXN_LAYOUT_VERSION;
    txn->layout[2] = WILL_TXN_RESOURCES;
    txn->layout[3] = TXN_DIRECTORY_VERSION;
    txn->store_ready = !store || txn->local != config->master;
    if (txn->local == config->master) {
        txn->master_epoch = will_wcp_epoch(net);
        if (!store && !txn_load(txn, txn->layout)) {
            free(txn);
            return NULL;
        }
    }
    will_member_hooks_t hooks = {txn_snapshot, txn_restore, changed, txn};
    txn->members =
        will_member_create(net, config->master, config->roster, hooks);
    if (!txn->members) {
        free(txn);
        return NULL;
    }
    for (size_t index = 0; index < sizeof(types) / sizeof(types[0]); ++index) {
        if (!will_wcp_register(net, types[index], receive, txn)) {
            while (index)
                will_wcp_register(net, types[--index], NULL, NULL);
            will_member_destroy(txn->members);
            free(txn);
            return NULL;
        }
    }
    return txn;
}
will_txn_t *will_txn_create(will_wcp_t *net, const will_txn_config_t *config) {
    return txn_create(net, config, NULL);
}
bool will_txn_bind_layout(will_txn_t *txn, will_wcp_t *net, uint64_t base,
                          uint32_t page_size) {
    if (!txn || txn->net != net || !page_size)
        return false;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    memcpy(layout, txn->layout, sizeof(layout));
    will_wcp_write_le(layout + TXN_LAYOUT_BASE, base, 8);
    will_wcp_write_le(layout + TXN_LAYOUT_PAGE_SIZE, page_size, 4);
    if (txn->layout_bound)
        return !memcmp(txn->layout, layout, sizeof(layout));
    if (will_txn_view(txn)->version ||
        (txn->store && txn->local == txn->config.master && txn->store_ready))
        return false;
    if ((!txn->store_ready && !txn_load(txn, layout)) ||
        !will_member_bind_layout(txn->members, layout))
        return false;
    memcpy(txn->layout, layout, sizeof(layout));
    txn->layout_bound = true;
    txn->store_ready = true;
    return true;
}
void txn_cancel_links(will_txn_t *txn) {
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        will_wcp_cancel(txn->net, txn->links[id].ticket);
}
void will_txn_destroy(will_txn_t *txn) {
    if (!txn)
        return;
    txn_cancel_links(txn);
    for (size_t index = 0; index < sizeof(types) / sizeof(types[0]); ++index)
        will_wcp_register(txn->net, types[index], NULL, NULL);
    will_member_destroy(txn->members);
    free(txn);
}
const will_member_view_t *will_txn_view(const will_txn_t *txn) {
    return txn ? will_member_view(txn->members) : NULL;
}
will_txn_state_t will_txn_state(const will_txn_t *txn) {
    return txn ? txn->state : WILL_TXN_IDLE;
}
bool will_txn_ready(const will_txn_t *txn) {
    if (!txn || txn->state == WILL_TXN_PREPARING ||
        !will_member_ready(txn->members))
        return false;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (txn->links[id].ticket)
            return false;
    return true;
}
void will_txn_poll(will_txn_t *txn, uint64_t now) {
    if (!txn || now < txn->now)
        return;
    txn->now = now;
    if (!txn->store_ready) {
        if (txn->store_attempted)
            return;
        txn->store_attempted = true;
        txn->store_ready = txn_load(txn, txn->layout);
        if (!txn->store_ready)
            return;
    }
    now = will_wcp_service_now_ms(txn->net, now);
    will_member_poll(txn->members, now);
    if (txn->state != WILL_TXN_PREPARING || txn->local != txn->config.master)
        return;
    if (txn->failed || now >= txn->deadline ||
        txn->version != will_txn_view(txn)->version ||
        !will_member_ready(txn->members))
        txn_decide(txn, false);
    else if (txn->votes == txn->config.roster) {
        will_wcp_status_t status =
            txn->staged ? txn->participant.progress(txn->participant.ctx)
                        : WILL_WCP_OK;
        if (status != WILL_WCP_BUSY)
            txn_decide(txn, status == WILL_WCP_OK);
    }
}

bool will_txn_committed(const will_txn_t *txn, uint8_t requester, uint32_t id,
                        uint8_t page, uint32_t view) {
    return txn && txn->state == WILL_TXN_COMMITTED && txn->version == view &&
           txn->resource == page && txn->requester == requester && txn->request_id == id;
}
uint64_t will_txn_deadline(const will_txn_t *txn) { return txn->deadline; }
uint64_t will_txn_saves(const will_txn_t *txn) { return txn->saves; }
