#include "rpc_internal.h"

static void transport_done(will_wcp_status_t status, void *ctx) {
    pending_t *p = ctx;
    p->ticket = 0;
    if (p->id && status != WILL_WCP_OK)
        rpc_complete(p,
                     status == WILL_WCP_TIMEOUT ? WILL_WCP_RPC_TIMEOUT
                                                : WILL_WCP_RPC_LINK,
                     NULL, 0);
}

will_wcp_status_t will_wcp_rpc_request(will_wcp_rpc_t *rpc, uint8_t peer,
                                       will_wcp_type_t op, uint64_t object,
                                       uint32_t version, const void *data,
                                       size_t length, uint64_t timeout,
                                       will_wcp_rpc_done_t done, void *ctx) {
    will_wcp_type_t response = rpc_response_type(op);
    if (!rpc || rpc->closing || !response || !done || (!data && length) ||
        !timeout || length > WILL_WCP_MAX_MESSAGE - REQUEST_HEADER)
        return WILL_WCP_INVALID;
    uint64_t now = will_wcp_service_now_ms(rpc->wcp, rpc->now);
    if (timeout > UINT64_MAX - now)
        return WILL_WCP_INVALID;
    will_wcp_node_status_t node;
    if (!will_wcp_node_status(rpc->wcp, peer, &node) || !node.online)
        return WILL_WCP_OFFLINE;
    if (rpc->next == UINT32_MAX)
        return WILL_WCP_BUSY;
    for (unsigned i = 0; i < PENDING_COUNT; ++i) {
        pending_t *p = &rpc->pending[i];
        if (p->id)
            continue;
        *p = (pending_t){.owner = rpc,
                         .id = ++rpc->next,
                         .peer = peer,
                         .response = response,
                         .deadline = now + timeout,
                         .epoch = node.epoch,
                         .done = done,
                         .ctx = ctx};
        will_wcp_write_le(rpc->buffer, object, 8);
        will_wcp_write_le(rpc->buffer + 8, version, 4);
        will_wcp_options_t options = {
            .reliable = true,
            .transaction = p->id,
            .priority = op == WILL_WCP_PAGE_COMMIT || op == WILL_WCP_TASK_CREATE
                            ? WILL_WCP_P0
                            : WILL_WCP_P1};
        will_wcp_status_t status = will_wcp_send_prefixed_until(
            rpc->wcp, peer, op, rpc->buffer, REQUEST_HEADER, data, length, &options,
            p->deadline, transport_done, p, &p->ticket);
        if (status != WILL_WCP_OK)
            p->id = 0;
        return status;
    }
    return WILL_WCP_BUSY;
}

will_wcp_status_t will_wcp_rpc_apply(will_wcp_rpc_t *rpc, uint8_t peer,
    uint64_t object, uint32_t generation, const will_rpc_apply_t *q, bool query,
    uint64_t timeout, will_wcp_rpc_done_t done, void *ctx) {
    if (!rpc || !q || !q->request || !q->owner_epoch || !q->length ||
        q->length > 4096)
        return WILL_WCP_INVALID;
    will_wcp_node_status_t node;
    if (!will_wcp_node_status(rpc->wcp, peer, &node) || !node.online ||
        node.epoch != q->owner_epoch)
        return WILL_WCP_OFFLINE;
    uint8_t in[WILL_RPC_APPLY_REQUEST_SIZE] = {query};
    will_wcp_write_le(in + 1, q->owner_epoch, 8);
    will_wcp_write_le(in + 9, q->request, 4);
    will_wcp_write_le(in + 13, q->ownership, 4);
    will_wcp_write_le(in + 17, q->offset, 4);
    will_wcp_write_le(in + 21, q->length, 4);
    will_wcp_write_le(in + 25, q->function, 4);
    will_wcp_write_le(in + 29, q->version, 4);
    will_wcp_write_le(in + 33, q->argument, 4);
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_APPLY, object, generation,
                                in, sizeof(in), timeout, done, ctx);
}
