#include "willos/wcode/wcp_adapter.h"

will_wcp_status_t will_wcode_wcp_fetch(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t code_id, uint32_t version,
                                       uint32_t block, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx) {
    uint8_t body[4];
    will_wcp_write_le(body, block, sizeof(body));
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_CODE_REQ, code_id, version,
                                body, sizeof(body), timeout_ms, done, ctx);
}
