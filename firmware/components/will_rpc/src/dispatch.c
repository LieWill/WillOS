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

static bool apply_service_valid(const will_rpc_apply_service_t *service) {
    if (!service->method_count)
        return true;
    if (!service->methods || service->method_count > 64 ||
        !service->read || !service->write)
        return false;
    for (size_t i = 0; i < service->method_count; ++i) {
        const will_rpc_apply_entry_t *method = &service->methods[i];
        if (!method->id || !method->version || !method->run)
            return false;
        for (size_t j = 0; j < i; ++j)
            if (service->methods[j].id == method->id &&
                service->methods[j].version == method->version)
                return false;
    }
    return true;
}

static will_wcp_rpc_result_t apply_execute(will_wcp_rpc_t *rpc, uint64_t object,
    uint32_t generation, const uint8_t *in, uint8_t *out, size_t capacity,
    size_t *length) {
    const will_rpc_apply_service_t *service = &rpc->providers.apply_service;
    const will_rpc_apply_t request = {
        .owner_epoch = will_wcp_read_le(in + 1, 8),
        .request = will_wcp_read_le(in + 9, 4),
        .ownership = will_wcp_read_le(in + 13, 4),
        .offset = will_wcp_read_le(in + 17, 4),
        .length = will_wcp_read_le(in + 21, 4),
        .function = will_wcp_read_le(in + 25, 4),
        .version = will_wcp_read_le(in + 29, 4),
        .argument = will_wcp_read_le(in + 33, 4),
    };
    if (!request.length || request.length > 4096 || request.length > capacity)
        return WILL_WCP_RPC_DENIED;
    const will_rpc_apply_entry_t *entry = NULL;
    for (size_t i = 0; i < service->method_count; ++i)
        if (service->methods[i].id == request.function &&
            service->methods[i].version == request.version) {
            entry = &service->methods[i];
            break;
        }
    if (!entry)
        return WILL_WCP_RPC_DENIED;
    void *ctx = rpc->providers.ctx;
    uint32_t value = 0;
    will_status_t status = service->read(ctx, object, generation, &request, out);
    if (status == WILL_ERR_INVALID)
        return WILL_WCP_RPC_DENIED;
    if (!status && !entry->run(out, request.length, request.argument, &value))
        status = WILL_ERR_REJECTED;
    if (!status)
        status = service->write(ctx, object, generation, &request, out);
    out[0] = status == WILL_OK          ? 0
             : status == WILL_ERR_BUSY  ? 1
             : status == WILL_ERR_STALE ? 2
                                        : 3;
    will_wcp_write_le(out + 1, status ? 0 : value, 4);
    *length = WILL_RPC_APPLY_REPLY_SIZE;
    return WILL_WCP_RPC_OK;
}

static will_wcp_rpc_result_t apply_provider(
    will_wcp_rpc_t *rpc, const will_wcp_message_t *msg,
    const will_wcp_node_status_t *node, size_t header, size_t *length) {
    const uint8_t *in = msg->data + REQUEST_HEADER;
    uint8_t *out = rpc->buffer + header;
    if (!rpc->apply || !node->online || !msg->peer ||
        msg->peer > WILL_WCP_MAX_NODES ||
        msg->length != REQUEST_HEADER + WILL_RPC_APPLY_REQUEST_SIZE ||
        in[0] > 1 || will_wcp_read_le(in + 1, 8) != will_wcp_epoch(rpc->wcp))
        return WILL_WCP_RPC_DENIED;
    uint32_t id = will_wcp_read_le(in + 9, 4);
    if (!id)
        return WILL_WCP_RPC_DENIED;
    uint64_t object = will_wcp_read_le(msg->data, 8);
    uint32_t version = will_wcp_read_le(msg->data + 8, 4);
    apply_record_t *last = &rpc->apply[msg->peer];
    if (last->epoch == node->epoch && last->id == id) {
        if (last->object != object || last->version != version ||
            memcmp(last->key, in + 1, sizeof(last->key)))
            return WILL_WCP_RPC_DENIED;
        if (last->result == WILL_WCP_RPC_OK) {
            memcpy(out, last->reply, sizeof(last->reply));
            *length = sizeof(last->reply);
        }
        return last->result;
    }
    if (in[0] || (last->epoch == node->epoch && last->id > id))
        return WILL_WCP_RPC_MISSING;
    if (rpc->providers.apply_ready &&
        !rpc->providers.apply_ready(rpc->providers.ctx, msg->peer))
        return WILL_WCP_RPC_DENIED;
    *last = (apply_record_t){.epoch = node->epoch, .id = id, .object = object,
                             .version = version, .result = WILL_WCP_RPC_DENIED};
    memcpy(last->key, in + 1, sizeof(last->key));
    size_t capacity = sizeof(rpc->buffer) - header;
    will_wcp_rpc_result_t result;
    if (rpc->providers.apply_service.method_count)
        result = apply_execute(rpc, object, version, in, out, capacity, length);
    else
        result = rpc->providers.apply(
            rpc->providers.ctx, WILL_WCP_APPLY, msg->peer, object, version,
            in, WILL_RPC_APPLY_REQUEST_SIZE, out, capacity, length);
    if ((unsigned)result > WILL_WCP_RPC_CORRUPT ||
        (result == WILL_WCP_RPC_OK && *length != sizeof(last->reply)))
        result = WILL_WCP_RPC_CORRUPT;
    last->result = result;
    if (result == WILL_WCP_RPC_OK)
        memcpy(last->reply, out, sizeof(last->reply));
    return result;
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
    if (msg->type == WILL_WCP_CODE_REQ)
        provider = rpc->providers.code;
    if (msg->type == WILL_WCP_TASK_CREATE)
        provider = rpc->providers.task;
    will_wcp_node_status_t node;
    if (!will_wcp_node_status(wcp, msg->peer, &node))
        return false;
    size_t header = node.compact ? 1 : RESPONSE_HEADER;
    /* A read-only, exactly sized code chunk can fill the transport's own
     * reservation. Never reserve before validating the immutable identity.
     * Generic/legacy/ad-hoc providers and APPLY keep the original path. */
    if (msg->type == WILL_WCP_CODE_REQ && provider && rpc->providers.code_reply_size) {
        uint64_t object=will_wcp_read_le(msg->data,8);
        uint32_t version=will_wcp_read_le(msg->data+8,4);
        const uint8_t *in=msg->data+REQUEST_HEADER;
        size_t in_len=msg->length-REQUEST_HEADER;
        size_t amount=rpc->providers.code_reply_size(rpc->providers.ctx,msg->peer,object,version,in,in_len);
        will_wcp_peer_limits_t caps;
        if (amount && amount<=sizeof(rpc->buffer)-header &&
            will_wcp_peer_limits(wcp,msg->peer,&caps)) {
            will_wcp_options_t opt={header+amount<=caps.single_payload?WILL_WCP_P1:WILL_WCP_P2,
                                     true,msg->transaction};
            will_wcp_reservation_t reservation; uint8_t *out;
            if (will_wcp_tx_reserve(wcp,msg->peer,response,header+amount,&opt,0,&reservation,&out)==WILL_WCP_OK) {
                size_t produced=0;
                will_wcp_rpc_result_t r=provider(rpc->providers.ctx,msg->type,msg->peer,object,version,
                                               in,in_len,out+header,amount,&produced);
                if (r==WILL_WCP_RPC_OK && produced==amount) {
                    out[0]=r;
                    if (!node.compact) will_wcp_write_le(out+1,rpc_checksum(out+header,amount),4);
                    if (will_wcp_tx_submit(reservation,NULL,NULL,NULL)==WILL_WCP_OK) {
                        if (node.compact && will_wcp_secure(wcp)) will_wcp_response_queued(wcp);
                    } else will_wcp_tx_release(reservation);
                    /* The provider ran once; a publication failure retains
                     * the old accepted/request-business-timeout contract. */
                    return true;
                }
                will_wcp_tx_release(reservation);
                /* An inconsistent sizing result must not publish a partially
                 * filled reserved message. The fallback is a status reply. */
                if ((unsigned)r>WILL_WCP_RPC_CORRUPT || r==WILL_WCP_RPC_OK || produced>amount)
                    r=WILL_WCP_RPC_CORRUPT;
                uint8_t error[RESPONSE_HEADER]={r};
                if (!node.compact) will_wcp_write_le(error+1,rpc_checksum(error+header,0),4);
                opt.priority=WILL_WCP_P1;
                if (will_wcp_send(wcp,msg->peer,response,error,header,&opt,NULL,NULL,NULL)==WILL_WCP_OK &&
                    node.compact && will_wcp_secure(wcp)) will_wcp_response_queued(wcp);
                return true;
            }
        }
    }
    size_t length = 0;
    will_wcp_rpc_result_t result = WILL_WCP_RPC_MISSING;
    if (msg->type == WILL_WCP_APPLY)
        result = apply_provider(rpc, msg, &node, header, &length);
    else if (provider)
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
    /* Compact WCP can also confirm a matching request from the accepted
     * first fragment of a queued reply. The transport owns eligibility
     * (including authentication and request shape); the RPC result still
     * requires complete reassembly and business-level validation. */
    if (queued == WILL_WCP_OK && node.compact && known && will_wcp_secure(wcp))
        will_wcp_response_queued(wcp);
    return true;
}

static void unregister_operation(will_wcp_t *wcp, unsigned i) {
    will_wcp_register(wcp, operations[i].request, NULL, NULL);
    will_wcp_register(wcp, operations[i].response, NULL, NULL);
}

will_wcp_rpc_t *will_wcp_rpc_create(will_wcp_t *wcp,
                                    const will_wcp_providers_t *providers) {
    if (!wcp || (providers && !apply_service_valid(&providers->apply_service)))
        return NULL;
    will_wcp_rpc_t *rpc = calloc(1, sizeof(*rpc));
    if (!rpc)
        return NULL;
    rpc->wcp = wcp;
    if (providers)
        rpc->providers = *providers;
    if (rpc->providers.apply || rpc->providers.apply_service.method_count) {
        rpc->apply = calloc(WILL_WCP_MAX_NODES + 1, sizeof(*rpc->apply));
        if (!rpc->apply) {
            free(rpc);
            return NULL;
        }
    }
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
    free(rpc->apply);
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
    free(rpc->apply);
    free(rpc);
}
