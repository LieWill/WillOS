#pragma once
#include "willos/dthread/service.h"
#include "willos/wcode/stub.h"
#include "willos/wdsm/memory.h"

enum { WILL_DTHREAD_VALUE_MAX = 128 };
typedef enum {
    WILL_DTHREAD_NONE,
    WILL_DTHREAD_VALUE,
    WILL_DTHREAD_REF
} will_dthread_kind_t;
typedef enum {
    WILL_DTHREAD_PENDING,
    WILL_DTHREAD_SUCCESS,
    WILL_DTHREAD_CANCELLED,
    WILL_DTHREAD_FAILED,
    WILL_DTHREAD_UNKNOWN
} will_dthread_terminal_t;

/* By-value bytes use an application-defined, pointer-free canonical schema.
 * REF: count requests an inline read-only snapshot of the first count bytes.
 * Owner captures it through WDSM only after the worker exits; never a grant. */
typedef struct {
    will_dthread_kind_t kind;
    uint16_t count;
    will_mem_ref_t ref;
    uint8_t bytes[WILL_DTHREAD_VALUE_MAX];
} will_dthread_value_t;
typedef struct {
    uint16_t count;
    uint8_t bytes[WILL_DTHREAD_ARGS_MAX];
} will_dthread_args_t;
typedef will_status_t (*will_dthread_start_t)(will_sched_control_t *,
                                              const will_dthread_args_t *,
                                              will_dthread_value_t *);
typedef struct {
    will_function_id_t id;
    will_version_t version;
    uint32_t schema; /* nonzero; bump when argument/result layout changes */
    will_dthread_kind_t returns;
    will_dthread_start_t key; /* local typed symbol, never serialized */
    bool
        paged; /* true: key is a name only; actually run verified manifest PC */
    will_sched_requirements_t resources;
} will_dthread_binding_t;
typedef struct {
    const will_dthread_binding_t *bindings;
    size_t count;
    bool serve;            /* false: caller-only */
    bool controlled_fault; /* only the dedicated C61 64 KiB fault firmware */
} will_dthread_registry_t;
typedef struct {
    uint32_t id, version, page, page_version, offset, schema;
    uint16_t abi;
    will_dthread_kind_t returns;
    uint8_t digest[32], layout[32], build[WILL_WCODE_BUILD_ID_BYTES];
} will_dthread_identity_t;
typedef struct {
    will_node_id_t caller, worker;
    will_epoch_t caller_epoch, worker_epoch;
    will_request_id_t request;
    will_dthread_identity_t code;
    will_dthread_args_t args;
} will_dthread_handle_t;
typedef struct {
    will_status_t status,
        error; /* operation status; execution error separately */
    will_dthread_terminal_t terminal;
    will_local_thread_t thread;
    will_dthread_value_t value;
} will_dthread_outcome_t;
enum { WILL_DTHREAD_FORGET = WILL_DTHREAD_REAP + 1 };
/* NOTIFY borrows result for the duration of the owner callback. Not a receipt
 * or write grant. REAP can always recover a lost notification. */
typedef void (*will_dthread_completion_v2_t)(void *, will_node_id_t worker,
                                             will_epoch_t worker_epoch,
                                             will_request_id_t request,
                                             const will_dthread_outcome_t *);

typedef struct will_offload will_offload_t;
will_offload_t *will_offload_open(will_wcp_t *, will_txn_t *, will_sched_t *,
                                  will_wdsm_memory_t *,
                                  const will_code_catalog_t *,
                                  const will_code_manifest_t *,
                                  const will_dthread_registry_t *,
                                  uint32_t storage, unsigned priority);
will_status_t will_offload_close(will_offload_t *);
void will_offload_poll(will_offload_t *, uint64_t now);
uint64_t will_offload_deadline(const will_offload_t *);
/* Borrow an explicit-mapping space for this service only. Attach/detach with
 * no live paged job. Loader callbacks run in the scheduled worker. */
will_status_t will_offload_set_space(will_offload_t *, will_code_space_t *,
                                     const will_wcode_loader_config_t *);
will_wcp_rpc_result_t will_offload_provider(will_offload_t *, uint8_t peer,
                                            uint64_t object, uint32_t version,
                                            const uint8_t *, size_t, uint8_t *,
                                            size_t, size_t *);
will_status_t will_offload_prepare(will_offload_t *, will_node_id_t worker,
                                   will_epoch_t worker_epoch,
                                   will_dthread_start_t, const void *, size_t,
                                   will_dthread_handle_t *);
will_wcp_status_t will_offload_send(will_offload_t *, will_wcp_rpc_t *,
                                    const will_dthread_handle_t *, unsigned op,
                                    uint32_t timeout_ms, will_wcp_rpc_done_t,
                                    void *);
bool will_dthread_decode_outcome(const will_dthread_handle_t *, const uint8_t *,
                                 size_t, will_dthread_outcome_t *);
/* Wait for the correlated authenticated completion hint, not its value.
 * Owner only. WILL_OK means the callback is retained or called immediately.
 * It is completed once on notification, bounded timeout, eviction or close.
 * REAP remains the authoritative result. */
typedef void (*will_offload_notice_done_t)(will_status_t, void *);
will_status_t will_offload_wait_notice(will_offload_t *,
    const will_dthread_handle_t *, uint32_t timeout_ms,
    will_offload_notice_done_t, void *);
bool will_offload_notify(will_offload_t *, const will_wcp_message_t *,
                         will_epoch_t peer_epoch, will_dthread_completion_v2_t,
                         void *);
