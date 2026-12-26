#ifndef WILL_WCP_RPC_H
#define WILL_WCP_RPC_H
#include "willos/net/wcp.h"

typedef struct will_wcp_rpc will_wcp_rpc_t;
typedef enum {
    WILL_WCP_RPC_OK,
    WILL_WCP_RPC_DENIED,
    WILL_WCP_RPC_MISSING,
    WILL_WCP_RPC_CORRUPT,
    WILL_WCP_RPC_TIMEOUT,
    WILL_WCP_RPC_LINK
} will_wcp_rpc_result_t;
/* Provider writes at most capacity bytes. The result buffer is borrowed during
 * callbacks. */
typedef will_wcp_rpc_result_t (*will_wcp_provider_t)(
    void *, will_wcp_type_t operation, uint8_t peer, uint64_t object,
    uint32_t version, const uint8_t *input, size_t input_length,
    uint8_t *output, size_t capacity, size_t *output_length);
typedef void (*will_wcp_rpc_done_t)(will_wcp_rpc_result_t, const uint8_t *,
                                    size_t, void *);
typedef struct {
    will_wcp_provider_t page, code, task;
    void *ctx;
    will_wcp_provider_t apply;
} will_wcp_providers_t;
will_wcp_rpc_t *will_wcp_rpc_create(will_wcp_t *, const will_wcp_providers_t *);
void will_wcp_rpc_destroy(will_wcp_rpc_t *);
void will_wcp_rpc_poll(will_wcp_rpc_t *, uint64_t now_ms);
/* Timeout starts at submission on the shared monotonic clock. A reply at
 * or after the deadline reports TIMEOUT even before the next RPC poll.
 * A timeout does not imply that the remote operation was rolled back. */
will_wcp_status_t will_wcp_rpc_request(will_wcp_rpc_t *, uint8_t peer,
                                       will_wcp_type_t op, uint64_t object,
                                       uint32_t version, const void *data,
                                       size_t size, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx);
/* On the owner task, cancel one pending request matching done and ctx.
 * The matching callback runs inline with LINK before this returns true. */
bool will_wcp_rpc_cancel(will_wcp_rpc_t *, will_wcp_rpc_done_t done, void *ctx);
typedef struct {
    uint64_t ok, failed, timed_out;
} will_wcp_rpc_stats_t;
void will_wcp_rpc_stats(const will_wcp_rpc_t *, will_wcp_rpc_stats_t *);

uint64_t will_rpc_deadline_ms(const will_wcp_rpc_t *);
#endif
