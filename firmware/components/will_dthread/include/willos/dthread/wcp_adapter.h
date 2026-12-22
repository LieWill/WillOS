#ifndef WILL_DTHREAD_WCP_ADAPTER_H
#define WILL_DTHREAD_WCP_ADAPTER_H
#include "willos/rpc/wcp_rpc.h"

/* The provider owns admission and execution. A timeout leaves the remote
 * execution outcome unknown, so callers must resolve it before retrying. */
will_wcp_status_t will_dthread_wcp_create(will_wcp_rpc_t *rpc, uint8_t peer,
                                          uint64_t entry, uint32_t version,
                                          const void *args, size_t args_length,
                                          uint64_t timeout_ms,
                                          will_wcp_rpc_done_t done, void *ctx);
#endif
