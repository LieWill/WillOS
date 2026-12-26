#ifndef WILLOS_DTHREAD_SERVICE_H
#define WILLOS_DTHREAD_SERVICE_H

#include "willos/rpc/wcp_rpc.h"
#include "willos/sched/scheduler.h"
#include "willos/txn/transaction.h"
#include "willos/wcode/catalog.h"

enum { WILL_DTHREAD_ARGS_MAX = 128 };
typedef struct will_dthread_service will_dthread_service_t;
typedef uint32_t (*will_dthread_fn)(will_sched_control_t *, const uint8_t *,
                                    size_t);

typedef struct {
    will_function_id_t id;
    will_version_t version;
    will_sched_requirements_t resources;
    /* C61 code-fault builds allow NULL for a registered paged function.
     * Its ABI is identical to will_dthread_fn. Reserve at least 16 KiB stack. */
    will_dthread_fn execute;
} will_dthread_entry_t;

typedef enum {
    WILL_DTHREAD_RESOURCES = 1,
    WILL_DTHREAD_CREATE,
    WILL_DTHREAD_QUERY,
    WILL_DTHREAD_CANCEL,
    WILL_DTHREAD_REAP,
} will_dthread_operation_t;

typedef struct {
    will_status_t status;
    will_local_thread_t thread;
    will_local_state_t state;
    uint32_t result;
    will_sched_resources_t resources;
} will_dthread_reply_t;

/* Use the service on the WCP owner task. Scheduler and installed function
 * registry are borrowed. A NULL txn is reserved for local scheduling; remote
 * provider calls require a synchronized view. Remote jobs run cooperatively
 * with fixed service priority and caller-supplied serialized bytes. */
will_dthread_service_t *
will_dthread_service_create(will_wcp_t *, will_txn_t *, will_sched_t *,
                            const will_code_catalog_t *,
                            const will_dthread_entry_t *, size_t count,
                            uint32_t storage_free, unsigned priority);
void will_dthread_service_poll(will_dthread_service_t *, uint64_t now_ms);
/* Positive terminal notification. QUERY/REAP remain available if lost. */
bool will_dthread_decode_completion(const will_wcp_message_t *,
                                    will_local_thread_t *, will_local_state_t *,
                                    uint32_t *result);
/* Cancel live jobs and return BUSY while any are executing. Keep the service
 * and scheduler alive and poll until terminal before destroying. */
will_status_t will_dthread_service_destroy(will_dthread_service_t *);
will_wcp_rpc_result_t will_dthread_provider(void *, will_wcp_type_t, uint8_t,
                                            uint64_t, uint32_t, const uint8_t *,
                                            size_t, uint8_t *, size_t,
                                            size_t *);

/* CREATE uses increasing nonzero request IDs per client boot and destination.
 * QUERY/CANCEL/REAP reuse CREATE's request ID and target boot epoch.
 * A successful result is independently decoded from the transport result. */
will_wcp_status_t
will_dthread_call(will_wcp_rpc_t *, will_node_id_t peer,
                  will_epoch_t target_epoch, will_dthread_operation_t operation,
                  will_request_id_t request, will_function_id_t entry,
                  will_version_t version, const void *arguments, size_t length,
                  uint32_t timeout_ms, will_wcp_rpc_done_t, void *);
bool will_dthread_decode(const uint8_t *, size_t, uint64_t observed_ms,
                         will_dthread_reply_t *);


uint64_t will_dthread_deadline_ms(const will_dthread_service_t *);
#endif
