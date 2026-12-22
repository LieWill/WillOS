#ifndef WILL_WDSM_WCP_ADAPTER_H
#define WILL_WDSM_WCP_ADAPTER_H
#include "willos/rpc/wcp_rpc.h"

/* The supplied version is the caller's page generation. The provider checks
 * bounds, permissions and generation before reporting the business result. */
will_wcp_status_t will_wdsm_wcp_read(will_wcp_rpc_t *rpc, uint8_t peer,
                                     uint64_t page, uint32_t generation,
                                     uint32_t offset, uint32_t length,
                                     uint64_t timeout_ms,
                                     will_wcp_rpc_done_t done, void *ctx);
will_wcp_status_t will_wdsm_wcp_commit(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t page, uint32_t generation,
                                       uint32_t offset, const void *data,
                                       size_t length, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx);
#endif
