#include "rpc_internal.h"

uint32_t rpc_checksum(const uint8_t *p, size_t length) {
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1)));
    }
    return ~crc;
}

bool rpc_response(will_wcp_rpc_t *rpc, const will_wcp_message_t *msg) {
    if (!msg->length || msg->data[0] > WILL_WCP_RPC_CORRUPT)
        return false;
    for (unsigned i = 0; i < PENDING_COUNT; ++i) {
        pending_t *p = &rpc->pending[i];
        if (p->id != msg->transaction || p->peer != msg->peer ||
            p->response != msg->type)
            continue;
        will_wcp_node_status_t node;
        if (!will_wcp_node_status(rpc->wcp, msg->peer, &node) ||
            node.epoch != p->epoch)
            return false;
        if (will_wcp_service_now_ms(rpc->wcp, rpc->now) >= p->deadline) {
            rpc_complete(p, WILL_WCP_RPC_TIMEOUT, NULL, 0);
            return true;
        }
        size_t header = node.compact ? 1 : RESPONSE_HEADER;
        if (msg->length < header)
            return false;
        size_t length = msg->length - header;
        const uint8_t *data = msg->data + header;
        will_wcp_rpc_result_t result = msg->data[0];
        if (!node.compact && rpc_checksum(data, length) != will_wcp_read_le(msg->data + 1, 4))
            result = WILL_WCP_RPC_CORRUPT;
        if (p->ticket && result != WILL_WCP_RPC_CORRUPT)
            will_wcp_confirm(rpc->wcp, p->ticket);
        rpc_complete(p, result, result == WILL_WCP_RPC_OK ? data : NULL,
                     result == WILL_WCP_RPC_OK ? length : 0);
        return true;
    }
    return false;
}
