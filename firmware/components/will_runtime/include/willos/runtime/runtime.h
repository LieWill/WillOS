#ifndef WILLOS_RUNTIME_H
#define WILLOS_RUNTIME_H

#include "willos/dthread/service.h"
#include "willos/wcode/pages.h"
#include "willos/wdsm/memory.h"

typedef struct will_runtime will_runtime_t;
/* Pure, bounded native operation on private scratch. No blocking or reentry. */
typedef struct {
    uint32_t id, version;
    bool (*run)(uint8_t *, uint32_t length, uint32_t argument, uint32_t *result);
} will_apply_entry_t;
typedef struct {
    will_mem_ref_t ref;
    uint8_t owner;
    uint64_t owner_epoch;
    uint32_t request, ownership, offset, length, function, version, argument;
} will_apply_request_t;
/* One outstanding ID per caller boot and owner, increasing. Query the original
 * owner with identical fields before issuing the next operation. Fresh writes
 * require a current membership view. A query retrieves only a matching saved
 * result, which is status (0 OK, 1 busy, 2 stale, 3 rejected) then 4 LE bytes. */
will_wcp_status_t will_runtime_apply(will_runtime_t *, const will_apply_request_t *,
    bool query, uint32_t timeout, will_wcp_rpc_done_t, void *);
typedef enum {
    WILL_RUNTIME_LOCAL,
    WILL_RUNTIME_SYNCHRONIZING,
    WILL_RUNTIME_ACTIVE,
    WILL_RUNTIME_STOPPING,
} will_runtime_state_t;

typedef struct {
    will_code_unit_id_t id;
    const uint8_t *bytes;
    size_t size;
} will_runtime_code_t;

/* Completion callbacks are optional and run on the WCP owner task. */
typedef void (*will_runtime_completion_t)(void *, will_node_id_t worker,
                                          will_epoch_t worker_epoch,
                                          will_request_id_t request,
                                          will_local_thread_t thread,
                                          will_local_state_t state,
                                          uint32_t result);

typedef struct {
    will_wcp_config_t network;
    uint8_t master, roster;
    will_gaddr_t base;
    uint32_t page_size, storage_free;
    unsigned job_priority;
    const will_code_catalog_t *catalog;
    const will_dthread_entry_t *entries;
    size_t entry_count;
    const will_runtime_code_t *code;
    size_t code_count;
    will_runtime_completion_t completed;
    void *completion_ctx;
    will_txn_t *(*open_transactions)(will_wcp_t *, uint8_t master,
                                     uint8_t roster);
    bool fixed_window;
    const will_code_manifest_t *pages;
    const will_runtime_code_t *images;
    size_t image_count;
    const will_apply_entry_t *methods;
    size_t method_count;
} will_runtime_config_t;

/* Open and drive from one service task. The config is copied for startup.
 * Installed registry, catalogs, manifests and images remain borrowed and
 * immutable until shutdown.
 * A null config opens local scheduling without a radio. */
will_runtime_t *will_runtime_open(const will_runtime_config_t *);
will_runtime_state_t will_runtime_state(const will_runtime_t *);
/* Close cancels blocking page pulls and may return BUSY while workers exit.
 * Retry until shutdown completes. Closing stops admission of new requests.
 * Call from the owning loop outside protocol callbacks. */
will_status_t will_runtime_close(will_runtime_t *);
will_sched_t *will_runtime_scheduler(const will_runtime_t *);
will_gaddr_space_t *will_runtime_addresses(const will_runtime_t *);
will_wdsm_memory_t *will_runtime_memory(const will_runtime_t *);
/* The view is borrowed until the next runtime update. */
const will_member_view_t *will_runtime_members(const will_runtime_t *);

/* Use the target epoch from the member view for all calls associated with
 * one remote thread request. Code fetch returns a bounded unit block. */
#ifdef ESP_PLATFORM
/* Queue short work from any application task to the radio owner. Stop all
 * producers before closing. ctx is borrowed until the single callback,
 * which receives NULL on shutdown. No blocking or recursive shutdown. */
typedef void (*will_runtime_action_t)(will_runtime_t *, void *);
will_status_t will_runtime_post(will_runtime_t *, will_runtime_action_t, void *);
#endif
/* Blocking loader adapter. Call from a worker while the owner services requests.
 * Close unblocks the worker with WILL_ERR_CANCELLED for a pending pull. */
#ifdef ESP_PLATFORM
will_status_t will_runtime_page_pull(void *, const will_code_page_t *, unsigned,
                                     void *, unsigned);
#endif
unsigned will_runtime_page_batch(will_runtime_t *, uint8_t);
will_wcp_status_t will_runtime_page_request(will_runtime_t *,
                                            const will_code_page_t *, unsigned,
                                            unsigned, uint32_t,
                                            will_wcp_rpc_done_t, void *);
enum { WILL_RUNTIME_CODE_BLOCK = 1024 };
will_wcp_status_t will_runtime_thread(
    will_runtime_t *, will_node_id_t peer, will_epoch_t target,
    will_dthread_operation_t operation, will_request_id_t request,
    will_function_id_t entry, will_version_t version, const void *arguments,
    size_t length, uint32_t timeout_ms, will_wcp_rpc_done_t done, void *ctx);
will_wcp_status_t will_runtime_code(will_runtime_t *, will_code_unit_id_t id,
                                    uint32_t block, uint32_t timeout_ms,
                                    will_wcp_rpc_done_t done, void *ctx);

#endif
