#ifndef WILL_WCP_RPC_H
#define WILL_WCP_RPC_H
#include "willos/net/wcp.h"
#include "willos/common/status.h"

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
enum { WILL_RPC_APPLY_REQUEST_SIZE = 37, WILL_RPC_APPLY_REPLY_SIZE = 5 };
typedef struct {
    uint64_t owner_epoch;
    uint32_t request, ownership, offset, length, function, version, argument;
} will_rpc_apply_t;

/* Pure, bounded operation on private scratch. No blocking or reentry. */
typedef struct {
    uint32_t id, version;
    bool (*run)(uint8_t *, uint32_t length, uint32_t argument, uint32_t *result);
} will_rpc_apply_entry_t;
typedef struct {
    const will_rpc_apply_entry_t *methods;
    size_t method_count;
    /* INVALID from read means that the wire request is rejected. */
    will_status_t (*read)(void *, uint64_t, uint32_t, const will_rpc_apply_t *, uint8_t *);
    will_status_t (*write)(void *, uint64_t, uint32_t, const will_rpc_apply_t *, const uint8_t *);
} will_rpc_apply_service_t;

typedef struct {
    will_wcp_provider_t page, code, task;
    void *ctx;
    will_wcp_provider_t apply;
    /* Admission for fresh APPLY. Cached results remain readable. */
    bool (*apply_ready)(void *, uint8_t peer);
    will_rpc_apply_service_t apply_service;
    /* Optional side-effect-free immutable CODE sizing. Zero means use the
     * ordinary provider path. The provider itself still validates and fills. */
    size_t (*code_reply_size)(void *, uint8_t, uint64_t, uint32_t, const uint8_t *, size_t);
} will_wcp_providers_t;
/* Keep one outstanding request per owner. Retry identical inputs or query
 * the last request without execution. IDs increase and both boot epochs
 * fence the replay cache, which lives in RAM. */
will_wcp_status_t will_wcp_rpc_apply(will_wcp_rpc_t *, uint8_t peer,
    uint64_t object, uint32_t generation, const will_rpc_apply_t *, bool query,
    uint64_t timeout_ms, will_wcp_rpc_done_t, void *);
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
