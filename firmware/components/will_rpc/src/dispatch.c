#include "rpc_internal.h"

static const struct {
    will_wcp_type_t request;
    will_wcp_type_t response;
} operations[] = {
    {WILL_WCP_PAGE_REQ, WILL_WCP_PAGE_DATA},
    {WILL_WCP_PAGE_COMMIT, WILL_WCP_PAGE_RESULT},
    {WILL_WCP_CODE_REQ, WILL_WCP_CODE_DATA},
    {WILL_WCP_TASK_CREATE, WILL_WCP_TASK_RESULT},
    {WILL_WCP_APPLY, WILL_WCP_APPLY_RESULT},
};

enum { OPERATION_COUNT = sizeof(operations) / sizeof(operations[0]) };

will_wcp_type_t rpc_response_type(will_wcp_type_t request) {
    for (unsigned i = 0; i < OPERATION_COUNT; ++i)
        if (operations[i].request == request)
            return operations[i].response;
    return 0;
}

static bool dispatch(will_wcp_t *wcp, const will_wcp_message_t *msg,
                     void *ctx) {
    will_wcp_rpc_t *rpc = ctx;
    if (!msg->transaction)
        return false;
    will_wcp_type_t response = rpc_response_type(msg->type);
    if (!response)
        return rpc_response(rpc, msg);
    if (msg->length < REQUEST_HEADER)
        return false;
    will_wcp_provider_t provider = rpc->providers.page;
    if (msg->type == WILL_WCP_APPLY)
        provider = rpc->providers.apply;
    if (msg->type == WILL_WCP_CODE_REQ)
        provider = rpc->providers.code;
    if (msg->type == WILL_WCP_TASK_CREATE)
        provider = rpc->providers.task;
    will_wcp_node_status_t node;
    if (!will_wcp_node_status(wcp, msg->peer, &node))
        return false;
    size_t header = node.compact ? 1 : RESPONSE_HEADER;
    size_t length = 0;
    will_wcp_rpc_result_t result = WILL_WCP_RPC_MISSING;
    if (provider)
        result = provider(
            rpc->providers.ctx, msg->type, msg->peer,
            will_wcp_read_le(msg->data, 8), will_wcp_read_le(msg->data + 8, 4),
            msg->data + REQUEST_HEADER, msg->length - REQUEST_HEADER,
            rpc->buffer + header,
            sizeof(rpc->buffer) - header, &length);
    if ((unsigned)result > WILL_WCP_RPC_CORRUPT ||
        length > sizeof(rpc->buffer) - header)
        result = WILL_WCP_RPC_CORRUPT;
    if (result != WILL_WCP_RPC_OK)
        length = 0;
    rpc->buffer[0] = result;
    if (!node.compact)
        will_wcp_write_le(rpc->buffer + 1,
                      rpc_checksum(rpc->buffer + RESPONSE_HEADER, length), 4);
    will_wcp_options_t options = {
        .reliable = true,
        .transaction = msg->transaction,
        .priority =
            response == WILL_WCP_APPLY_RESULT || response == WILL_WCP_PAGE_RESULT || response == WILL_WCP_TASK_RESULT
                ? WILL_WCP_P0
            : response == WILL_WCP_CODE_DATA ? WILL_WCP_P1
                                             : WILL_WCP_P2};
    will_wcp_peer_limits_t limits;
    bool known=will_wcp_peer_limits(wcp,msg->peer,&limits);
    if(response==WILL_WCP_CODE_DATA && known && header+length>limits.single_payload)
        options.priority=WILL_WCP_P2;
    /* The request is accepted once the provider has run. If the response queue
       is full, the caller reaches a business timeout without replaying effects.
     */
    will_wcp_status_t queued = will_wcp_send(wcp, msg->peer, response, rpc->buffer,
                                              header + length, &options, NULL, NULL, NULL);
    if (queued == WILL_WCP_OK && node.compact &&
        known &&
        header + length <= limits.single_payload)
        will_wcp_response_queued(wcp);
    return true;
}

static void unregister_operation(will_wcp_t *wcp, unsigned i) {
    will_wcp_register(wcp, operations[i].request, NULL, NULL);
    will_wcp_register(wcp, operations[i].response, NULL, NULL);
}

will_wcp_rpc_t *will_wcp_rpc_create(will_wcp_t *wcp,
                                    const will_wcp_providers_t *providers) {
    if (!wcp)
        return NULL;
    will_wcp_rpc_t *rpc = calloc(1, sizeof(*rpc));
    if (!rpc)
        return NULL;
    rpc->wcp = wcp;
    if (providers)
        rpc->providers = *providers;
    unsigned i = 0;
    for (; i < OPERATION_COUNT; ++i) {
        if (!will_wcp_register(wcp, operations[i].request, dispatch, rpc))
            break;
        if (!will_wcp_register(wcp, operations[i].response, dispatch, rpc)) {
            will_wcp_register(wcp, operations[i].request, NULL, NULL);
            break;
        }
    }
    if (i == OPERATION_COUNT)
        return rpc;
    while (i)
        unregister_operation(wcp, --i);
    free(rpc);
    return NULL;
}

void will_wcp_rpc_destroy(will_wcp_rpc_t *rpc) {
    if (!rpc || rpc->closing)
        return;
    rpc->closing = true;
    for (unsigned i = 0; i < OPERATION_COUNT; ++i)
        unregister_operation(rpc->wcp, i);
    for (unsigned i = 0; i < PENDING_COUNT; ++i)
        if (rpc->pending[i].id)
            rpc_complete(&rpc->pending[i], WILL_WCP_RPC_LINK, NULL, 0);
    free(rpc);
}
