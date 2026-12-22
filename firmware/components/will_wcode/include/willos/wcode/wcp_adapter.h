#ifndef WILL_WCODE_WCP_ADAPTER_H
#define WILL_WCODE_WCP_ADAPTER_H
#include "willos/rpc/wcp_rpc.h"

/* The result bytes have passed the WCP RPC CRC. The loader still validates
 * manifest, ABI and authenticity before caching, relocating or executing them.
 */
will_wcp_status_t will_wcode_wcp_fetch(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t code_id, uint32_t version,
                                       uint32_t block, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx);
#endif
