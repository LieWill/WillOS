#ifndef WILLOS_RUNTIME_H
#define WILLOS_RUNTIME_H

#include "willos/dthread/offload.h"
#include "willos/wcode/wcp_adapter.h"
#include "willos/wdsm/memory.h"

typedef struct will_runtime will_runtime_t;
typedef will_rpc_apply_entry_t will_apply_entry_t;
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

typedef will_wcode_blob_t will_runtime_code_t;

/* Completion callbacks are optional and run on the WCP owner task. */
typedef void (*will_runtime_completion_t)(void *, will_node_id_t worker,
                                          will_epoch_t worker_epoch,
                                          will_request_id_t request,
                                          will_local_thread_t thread,
                                          will_local_state_t state,
                                          uint32_t result);

typedef struct {
    will_wcp_config_t network;
    uint8_t master;
    will_node_mask_t roster;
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
                                     will_node_mask_t roster);
    bool fixed_window;
    const will_code_manifest_t *pages;
    const will_runtime_code_t *images;
    size_t image_count;
    const will_apply_entry_t *methods;
    size_t method_count;
    bool peer_pages; /* Opt-in ordinary 4KiB pool, whole-group deployment. */
    bool quorum; /* Opt in to healthy-majority readiness. */
    will_wcode_page_observer_t code_observed;
    void *code_observer_ctx;
    const will_dthread_registry_t *offload; /* optional, immutable, v2 only */
    will_dthread_completion_v2_t completed_v2; /* shares completion_ctx */
} will_runtime_config_t;

/* Open and drive from one service task. The config is copied for startup.
 * Installed registry, catalogs, manifests and images remain borrowed and
 * immutable until shutdown.
 * A null config opens local scheduling without a radio. */
will_runtime_t *will_runtime_open(const will_runtime_config_t *);
will_runtime_state_t will_runtime_state(const will_runtime_t *);
enum {
    WILL_BACKGROUND_INACTIVE = 1u << 0,
    WILL_BACKGROUND_CONTROL = 1u << 1,
    WILL_BACKGROUND_TX = 1u << 2,
    WILL_BACKGROUND_RX = 1u << 3,
    WILL_BACKGROUND_MEMORY = 1u << 4,
    WILL_BACKGROUND_TRANSACTION = 1u << 5,
};
typedef struct {
    will_wcp_pressure_t link;
    uint32_t reasons, internal_free, largest_internal;
    bool heap_known;
} will_runtime_background_t;
/* Owner only. Advises on new speculative bulk/prefetch/erase units.
 * A true result is not a reservation or permission for a directory change.
 * Required code fetches, votes, READY, commits and accepted requests never
 * use this gate. Check again before each background unit. */
bool will_runtime_background_sample(const will_runtime_t *,
                                     will_runtime_background_t *);
typedef struct {
    uint64_t calls, last_update_ms, max_gap_ms;
} will_runtime_owner_stats_t;
/* Owner only; gaps include intentional idle sleeps. */
void will_runtime_owner_stats(const will_runtime_t *, will_runtime_owner_stats_t *);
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
/* Queue short work from any application task to the radio owner. Stop all
 * producers before closing. ctx is borrowed until the single callback,
 * which receives NULL on shutdown. No blocking or recursive shutdown. */
typedef void (*will_runtime_action_t)(will_runtime_t *, void *);
will_status_t will_runtime_post(will_runtime_t *, will_runtime_action_t, void *);
bool will_runtime_application_task(const will_runtime_t *);
/* Owner-only typed offload service, borrowed. NULL if not configured. */
will_offload_t *will_runtime_offload(will_runtime_t *);
/* Blocking loader adapter. Call from a worker while the owner services requests.
 * Close unblocks the worker with WILL_ERR_CANCELLED for a pending pull. */
#ifdef ESP_PLATFORM
will_status_t will_runtime_page_pull(void *, const will_code_page_t *, unsigned,
                                     void *, unsigned);
/* Optional pipeline adapter. Only the loader task may begin and finish. */
extern const will_code_pull_async_t will_runtime_page_pull_async;
#ifdef CONFIG_WILL_CODE_FAULT
/* Loader task only. Owner must be servicing actions. Stop before close. */
will_status_t will_runtime_code_background_step(will_runtime_t *, bool demand);
#endif
#endif
unsigned will_runtime_page_batch(will_runtime_t *, uint8_t);
/* Adapter for will_wcode_start_with_batch. */
unsigned will_runtime_page_pull_batch(void *, const will_code_page_t *);
/* Plan on the owner directly, or query from the separate loader task. */
will_code_pull_plan_t will_runtime_page_plan(will_runtime_t *,
    const will_code_page_t *, bool enable);
will_code_pull_plan_t will_runtime_page_pull_plan(void *,
    const will_code_page_t *, bool enable);
will_wcp_status_t will_runtime_page_request(will_runtime_t *,
                                            const will_code_page_t *, unsigned,
                                            unsigned, uint32_t,
                                            will_wcp_rpc_done_t, void *);
enum { WILL_RUNTIME_CODE_BLOCK = WILL_WCODE_BLOCK_SIZE };
will_wcp_status_t will_runtime_thread(
    will_runtime_t *, will_node_id_t peer, will_epoch_t target,
    will_dthread_operation_t operation, will_request_id_t request,
    will_function_id_t entry, will_version_t version, const void *arguments,
    size_t length, uint32_t timeout_ms, will_wcp_rpc_done_t done, void *ctx);
will_wcp_status_t will_runtime_code(will_runtime_t *, will_code_unit_id_t id,
                                    uint32_t block, uint32_t timeout_ms,
                                    will_wcp_rpc_done_t done, void *ctx);

#endif
