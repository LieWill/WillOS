#include "willos/dthread/wcp_adapter.h"

will_wcp_status_t will_dthread_wcp_create(will_wcp_rpc_t *rpc, uint8_t peer,
                                          uint64_t entry, uint32_t version,
                                          const void *args, size_t args_length,
                                          uint64_t timeout_ms,
                                          will_wcp_rpc_done_t done, void *ctx) {
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_TASK_CREATE, entry, version,
                                args, args_length, timeout_ms, done, ctx);
}
