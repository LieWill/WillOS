#ifndef WILLOS_WDSM_MEMORY_H
#define WILLOS_WDSM_MEMORY_H

#include "willos/gaddr/gaddr.h"
#include "willos/wdsm/certificate.h"

enum { WILL_WDSM_BLOCK_BYTES = 256, WILL_WDSM_CACHE_SLOTS = 4 };

typedef struct will_wdsm_memory will_wdsm_memory_t;
typedef void (*will_wdsm_done_t)(will_status_t, void *);

typedef struct {
    uint64_t migration_count, migration_bytes, migration_batches, migration_failed;
    uint64_t fetch_count, fetch_bytes, local_hits, queue_wait_ms, pool_busy;
    uint64_t duplicate_batches, copied_bytes, scrubbed_bytes, nvs_commits;
    uint32_t max_migration_ms, max_service_gap_ms;
} will_wdsm_stats_t;

void will_wdsm_stats(const will_wdsm_memory_t *, will_wdsm_stats_t *);

/* One managed object per page. Pass this reference by value between nodes.
 * The allocation generation stays fixed across moves. Address alone cannot
 * distinguish a freed object from a later allocation at the same address. */
typedef struct {
    will_gaddr_t address;
    will_version_t generation;
} will_mem_ref_t;

/* Owner-task only. OK queues a directory operation, with one callback from
 * directory poll/destroy (already-local acquire completes inline). Other
 * returns have no callback. timeout_ms includes transfer. On accepted alloc,
 * out receives a provisional reference immediately. Use after callback OK
 * or after verifying the committed generation/owner on uncertain outcomes.
 * Only the current owner may free. Never call destroy or poll from callbacks.
 */
will_status_t will_mem_alloc(will_wdsm_memory_t *, uint32_t size,
                             will_mem_ref_t *out, uint16_t timeout_ms,
                             will_gaddr_done_t, void *);
will_status_t will_mem_acquire(will_wdsm_memory_t *, will_mem_ref_t,
                               uint16_t timeout_ms, will_gaddr_done_t, void *);
will_status_t will_mem_free(will_wdsm_memory_t *, will_mem_ref_t,
                            uint16_t timeout_ms, will_gaddr_done_t, void *);
/* Enable once, immediately after creation, before any directory operations. */
bool will_mem_enable_window(will_wdsm_memory_t *);
bool will_mem_faultable(const will_wdsm_memory_t *);
typedef void (*will_mem_visit_t)(will_status_t, void *data, uint32_t bytes,
                                 void *ctx);
/* Automatic acquisition followed by scoped native access on the service task.
 * Never retain the pointer, block, poll, or destroy from this callback. */
will_status_t will_vmem_access(will_wdsm_memory_t *, will_mem_ref_t,
                               uint16_t timeout_ms, will_mem_visit_t, void *);
/* One application task, outside locks. No blocking, nested DSM calls or
 * retained pointers. On migration failure the body is abandoned. */
typedef void (*will_vmem_body_t)(void *, uint32_t, void *);
/* Worker task only. Join the worker before closing the runtime. */
will_status_t will_vmem_run_pinned(will_wdsm_memory_t *, will_mem_ref_t,
    uint16_t timeout_ms, will_vmem_body_t, void *);
#ifdef CONFIG_WILL_PMA_WINDOW
will_status_t will_vmem_run(will_wdsm_memory_t *, will_mem_ref_t,
                            uint16_t timeout_ms, will_vmem_body_t, void *);
#endif
/* Service-task half of a fault handler. The caller supplies the original
 * reference, never just a recycled address. Resume only on callback OK. */
will_status_t will_vmem_resolve(will_wdsm_memory_t *, will_mem_ref_t,
                                uintptr_t fault, uint16_t timeout_ms,
                                will_gaddr_done_t, void *);
/* Synchronous local copies, byte offsets relative to the object. No implicit
 * migration. BUSY while frozen, REJECTED for a non-owner, NOT_FOUND if RAM
 * was lost. Caller buffers are borrowed for this call only. */
/* One outstanding snapshot per instance. Keep out alive until completion.
 * On error out is untouched. Local completion may run inline. */
will_status_t will_mem_fetch(will_wdsm_memory_t *, will_mem_ref_t, uint32_t offset,
                             void *out, uint32_t length, uint16_t timeout_ms,
                             will_wdsm_done_t, void *);
will_status_t will_mem_read(will_wdsm_memory_t *, will_mem_ref_t,
                            uint32_t offset, void *out, uint32_t size);
will_status_t will_mem_write(will_wdsm_memory_t *, will_mem_ref_t,
                             uint32_t offset, const void *data, uint32_t size);

/* Instantiate once on each node after starting the logical directory.
 * Borrow the services. Use the WCP owner task for all operations.
 * Peers exchange payloads directly.
 * No API blocks. Call poll after polling transactions and addresses. */
will_wdsm_memory_t *will_wdsm_memory_create(will_wcp_t *, will_txn_t *,
                                            will_gaddr_space_t *);
void will_wdsm_memory_destroy(will_wdsm_memory_t *);
void will_wdsm_memory_poll(will_wdsm_memory_t *, uint64_t now_ms);
/* Legacy APIs below accept unmanaged pages only.
 * Attach a caller-owned physical page after it is allocated locally. The
 * buffer remains borrowed until detach or destroy. Access it through the
 * local access API while attached. Detach before reattaching. A new
 * allocation may use a different buffer size within the logical page. */
will_status_t will_wdsm_attach(will_wdsm_memory_t *, will_page_id_t,
                               void *bytes, uint32_t size);
void will_wdsm_detach(will_wdsm_memory_t *, will_page_id_t);
will_status_t will_wdsm_local(will_wdsm_memory_t *, will_page_id_t,
                              will_range_t, void *bytes, bool write);
/* Open a remote extent in an empty slot. A slot owns its cached bytes for
 * its lease. A failed operation may leave the remote outcome unknown.
 * Remote replies must arrive within 500 ms, including relay time.
 * The callback receives its status once from poll or destroy. It may enqueue
 * another operation. Do not destroy the service or poll recursively. */
will_status_t will_wdsm_open(will_wdsm_memory_t *, unsigned slot,
                             will_page_id_t, will_range_t, will_wdsm_right_t,
                             will_wdsm_done_t, void *ctx);
will_status_t will_wdsm_cache_read(will_wdsm_memory_t *, unsigned slot,
                                   will_range_t, void *bytes);
will_status_t will_wdsm_cache_write(will_wdsm_memory_t *, unsigned slot,
                                    will_range_t, const void *bytes);
/* Ranges passed to cache read/write are page-relative. Commit only sends
 * the dirty range, retaining the lease. Writes are frozen while dirty data
 * has an unconfirmed commit. Retry commit on the same slot to reuse its
 * request ID, or discard the slot after an invalidation. */
will_status_t will_wdsm_flush(will_wdsm_memory_t *, unsigned slot,
                              will_wdsm_done_t, void *ctx);
/* Once close is queued, cached access returns STALE. Success frees the slot.
 * On callback failure discard the invalid slot before opening it again. */
will_status_t will_wdsm_close(will_wdsm_memory_t *, unsigned slot,
                              will_wdsm_done_t, void *ctx);
/* Local discard drops bytes and never claims that a remote write committed.
 * Remote authority expires at its lease deadline. */
will_status_t will_wdsm_discard(will_wdsm_memory_t *, unsigned slot);

#endif
