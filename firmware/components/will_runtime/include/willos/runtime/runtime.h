#ifndef WILLOS_RUNTIME_H
#define WILLOS_RUNTIME_H

#include "willos/dthread/service.h"
#include "willos/wdsm/memory.h"

typedef struct will_runtime will_runtime_t;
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
} will_runtime_config_t;

/* Open and drive from one service task. The config is copied for startup.
 * Installed registry/catalog and code bytes remain borrowed until shutdown.
 * A null config opens local scheduling without a radio. */
will_runtime_t *will_runtime_open(const will_runtime_config_t *);
will_runtime_state_t will_runtime_state(const will_runtime_t *);
/* Close may return BUSY while a cooperative task is exiting. Retry after
 * it becomes terminal. No new requests are accepted once closing starts.
 * Call from the owning loop outside protocol callbacks. */
will_status_t will_runtime_close(will_runtime_t *);
will_sched_t *will_runtime_scheduler(const will_runtime_t *);
will_gaddr_space_t *will_runtime_addresses(const will_runtime_t *);
will_wdsm_memory_t *will_runtime_memory(const will_runtime_t *);
/* The view is borrowed until the next runtime update. */
const will_member_view_t *will_runtime_members(const will_runtime_t *);

/* Use the target epoch from the member view for all calls associated with
 * one remote thread request. Code fetch returns a bounded unit block. */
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
