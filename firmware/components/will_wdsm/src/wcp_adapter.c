#include "willos/wdsm/wcp_adapter.h"
#include <stdlib.h>
#include <string.h>

will_wcp_status_t will_wdsm_wcp_read(will_wcp_rpc_t *rpc, uint8_t peer,
                                     uint64_t page, uint32_t generation,
                                     uint32_t offset, uint32_t length,
                                     uint64_t timeout_ms,
                                     will_wcp_rpc_done_t done, void *ctx) {
    if (!length || length > WILL_WCP_MAX_MESSAGE - 5 ||
        offset > UINT32_MAX - length)
        return WILL_WCP_INVALID;
    uint8_t range[8];
    will_wcp_write_le(range, offset, 4);
    will_wcp_write_le(range + 4, length, 4);
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_PAGE_REQ, page, generation,
                                range, sizeof(range), timeout_ms, done, ctx);
}

will_wcp_status_t will_wdsm_wcp_commit(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t page, uint32_t generation,
                                       uint32_t offset, const void *data,
                                       size_t length, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx) {
    if (!data || !length || length > WILL_WCP_MAX_MESSAGE - 16 ||
        offset > UINT32_MAX - length)
        return WILL_WCP_INVALID;
    uint8_t *body = malloc(length + 4);
    if (!body)
        return WILL_WCP_BUSY;
    will_wcp_write_le(body, offset, 4);
    memcpy(body + 4, data, length);
    will_wcp_status_t status =
        will_wcp_rpc_request(rpc, peer, WILL_WCP_PAGE_COMMIT, page, generation,
                             body, length + 4, timeout_ms, done, ctx);
    free(body);
    return status;
}
