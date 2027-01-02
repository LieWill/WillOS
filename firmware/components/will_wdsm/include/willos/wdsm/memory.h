#ifndef WILLOS_WDSM_MEMORY_H
#define WILLOS_WDSM_MEMORY_H

#include "willos/gaddr/gaddr.h"

typedef struct will_wdsm_memory will_wdsm_memory_t;
typedef void (*will_wdsm_done_t)(will_status_t, void *);

typedef struct {
    uint64_t sparse_sent, sparse_received, sparse_saved;
    uint64_t migration_count, migration_bytes, migration_batches, migration_failed;
    uint64_t fetch_count, fetch_bytes, local_hits, queue_wait_ms, pool_busy;
    uint64_t duplicate_batches, copied_bytes, scrubbed_bytes, nvs_commits;
    uint32_t max_migration_ms, max_service_gap_ms;
    uint16_t scrub_queue_depth, poisoned_pages;
    uint16_t backing_pages, allocated_pages, resident_pages, dirty_pages;
    uint64_t segment_hits, segment_misses, segment_replacements;
} will_wdsm_stats_t;

typedef struct {
    uint64_t acquired, data_tx, published, taken, redirects, frozen_retries, grants;
    uint64_t online_until;
    uint64_t directory_revision, directory_digest, leader_diagnostic_ms;
    uint32_t heartbeat_sequence, directory_mismatches, directory_repairs;
    bool directory_matches, hints_match;
    uint32_t hint_checkpoint, hint_exchanges, hints_learned;
    uint64_t local_hint_digest, leader_hint_digest;
    uint16_t waiting, frozen, quarantined;
    uint32_t beacons, keepalives, probes, queries, announcements, offline_events;
    uint32_t pipeline_early_stages, pipeline_credit_promotions;
    uint32_t fifo_wait_turns,fifo_wait_reordered,fifo_wait_deferred;
    uint64_t receipt_waits, receipt_wakes, receipt_drains, receipt_drain_hits;
    uint64_t receipt_reacquire_proofs;
    uint8_t receipt_occupied, receipt_staged; /* snapshot gauges; sum <= 6 */
    uint8_t alive; /* workers in ascending node order, excluding leader */
    bool online;
} will_wdsm_peer_stats_t;
bool will_mem_peer_online(const will_wdsm_memory_t *);
bool will_wdsm_peer_stats(const will_wdsm_memory_t *, will_wdsm_peer_stats_t *);
/* Experimental owner-task-only bounded pipeline. Default 3 descriptors; a
 * quiescent peer service can opt into 4 already-requested pages. Existing
 * WCP TX payload limits and single large message per peer remain unchanged.
 * Enable at both endpoints for the full four-request admission capacity.
 * Returns false on non-peer service or while a wait/send/retire is active. */
bool will_mem_peer_pipeline(will_wdsm_memory_t *, bool enabled);
/* Owner-only, default off unless CONFIG_WILL_WDSM_RECEIPT_WAKE is set.
 * An actual confirmed receipt release can advance
 * one previously capacity-blocked request, not acquire or grant it. Toggle
 * only with no wait/send/retire active; retained receipts may still drain. */
bool will_mem_peer_receipt_wake(will_wdsm_memory_t *, bool enabled);
/* Owner-only, default off: opportunistically confirm one historical TAKEN
 * when an acquisition is active, receipts approach capacity and control
 * transport has spare credit. No new timers or receive slots. */
bool will_mem_peer_receipt_drain(will_wdsm_memory_t *, bool enabled);
/* Owner-only, default off. Retire a local historical TAKEN receipt when
 * its original source itself authenticates a newer same-boot publication
 * of that exact generation/page. Never release a source RAM extent. */
bool will_mem_peer_receipt_proof(will_wdsm_memory_t *, bool enabled);
/* Owner-only admission order; no wire change. Toggle only at quiescence
 * (no active waits/sends/retires or controlled application scope). */
bool will_mem_peer_fault_fifo(will_wdsm_memory_t *,bool enabled);
bool will_mem_peer_fault_fifo_enabled(const will_wdsm_memory_t *);
bool will_mem_peer_fault_early_wake(will_wdsm_memory_t *,bool enabled);
bool will_mem_peer_fault_early_wake_enabled(const will_wdsm_memory_t *);

/* Owner task only. Default off. Enable transmission only when the entire
 * group supports sparse 4 KiB moves. Reception is always supported outside
 * the protected PMA window. The policy is sampled on batch submission. */
void will_wdsm_sparse_send(will_wdsm_memory_t *, bool enabled);

void will_wdsm_stats(const will_wdsm_memory_t *, will_wdsm_stats_t *);

/* Optional owner-task trace, timestamps are local monotonic milliseconds.
 * valid bits distinguish an event at time zero from an event not observed.
 * Records are bounded and oldest records can be overwritten. */
enum { WILL_WDSM_TRACE_PREPARE, WILL_WDSM_TRACE_AUTH, WILL_WDSM_TRACE_DATA,
       WILL_WDSM_TRACE_READY, WILL_WDSM_TRACE_FINISH, WILL_WDSM_TRACE_EVENTS };
enum { WILL_WDSM_TRACE_CAPACITY = 16 };
typedef struct {
    uint32_t sequence;
    uint8_t page, valid;
    uint64_t at_ms[WILL_WDSM_TRACE_EVENTS];
} will_wdsm_trace_t;
void will_wdsm_trace_enable(will_wdsm_memory_t *, bool enabled);
size_t will_wdsm_trace_read(const will_wdsm_memory_t *, will_wdsm_trace_t *, size_t capacity);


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
/* Check this handle against the local live token, not just a directory hint.
 * May succeed offline for a locally owned, unlocked ordinary pooled page. */
will_status_t will_mem_peer_local(will_wdsm_memory_t *,will_mem_ref_t,will_page_entry_t *);
/* Service-task lock for the ordinary peer pool. A locked page is inaccessible.
 * Unlock requires a fresh online lease; a route hint never confers authority. */
will_status_t will_mem_peer_lock(will_wdsm_memory_t *,will_mem_ref_t,bool locked);
/* Enable once, immediately after creation, before any directory operations. */
bool will_mem_enable_window(will_wdsm_memory_t *);
bool will_mem_faultable(const will_wdsm_memory_t *);
/* Experimental guarded backends. Call on the owner before any
 * allocation. Linux simulated nodes use different host VAs; C61 mode6
 * requires the complete reserved same-VA range, authenticated peer pages,
 * and the controlled fixture. No grant is conferred by pointer().
 * A controlled fault harness supplies its bound generation to resolve().
 * The old address may be reused after FREE: all application references
 * must have left their scope before FREE, just like the native design. */
bool will_mem_enable_peer_guarded(will_wdsm_memory_t *);
void *will_mem_peer_guarded_pointer(const will_wdsm_memory_t *,will_mem_ref_t);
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
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
will_status_t will_vmem_run(will_wdsm_memory_t *, will_mem_ref_t,
                            uint16_t timeout_ms, will_vmem_body_t, void *);
#endif
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
/* Controlled multi-page scope (two workers in experimental multi mode). Each ref names a page base and
 * current allocation generation. No duplicate pages, escaping pointers,
 * blocking in callbacks (except bounded application-task waits with
 * CONFIG_WILL_WDSM_MULTI_FAULT), or access outside declared refs. No hardware
 * grant survives return. Body receives the declared refs in caller order.
 * In multi mode two workers can wait independently; a page acquired by
 * both remains one local owned page, and the application must synchronize
 * conflicting reads/writes. Do not delete a worker during its scope. */
typedef void (*will_vmem_refs_body_t)(const will_mem_ref_t *,size_t,void *);
will_status_t will_vmem_run_refs(will_wdsm_memory_t *,const will_mem_ref_t *,
    size_t count,uint16_t timeout_ms,will_vmem_refs_body_t,void *);
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
typedef struct {
    unsigned contexts_peak,faults,restores,acquisitions,coalesced;
    unsigned switches,grant_switches,denied;
    unsigned fifo_selected,fifo_reordered,fifo_notifications,fifo_batches,fifo_waiter_timeouts;
    unsigned early_wake_batches,early_wake_workers;
} will_vmem_multi_stats_t;
/* Diagnostic counters; acquisitions are owner submissions, not RF frames. */
bool will_vmem_multi_stats(will_vmem_multi_stats_t *);
typedef struct {uint32_t ready_us,notify_us,scheduled_us,pma_us,resume_us;} will_vmem_fault_timing_t;
/* Current worker, within scope after a successful hardware fault restore. */
bool will_vmem_last_fault_timing(will_vmem_fault_timing_t *);
#endif
/* Service-task half of a fault handler. The caller supplies the original
 * reference, never just a recycled address. Resume only on callback OK. */
will_status_t will_vmem_resolve(will_wdsm_memory_t *, will_mem_ref_t,
                                uintptr_t fault, uint16_t timeout_ms,
                                will_gaddr_done_t, void *);
/* Remote snapshots use three outbound slots, including requests waiting for
 * transport capacity. Timeout includes queue wait. The owner copies the bytes
 * only when response space is available; this is not a snapshot of the
 * request-arrival instant. Keep out alive until completion. On error out
 * is untouched. Local completion may run inline. */
will_status_t will_mem_fetch(will_wdsm_memory_t *, will_mem_ref_t, uint32_t offset,
                             void *out, uint32_t length, uint16_t timeout_ms,
                             will_wdsm_done_t, void *);
/* Read 1..8 ranges of one object as one snapshot. Both the covering span
 * (including gaps on the wire) and packed length must fit 4096 bytes.
 * Ranges are copied on submission. Results are concatenated in caller order,
 * including overlaps. Same callback and output lifetime rules as fetch. */
will_status_t will_mem_fetchv(will_wdsm_memory_t *, will_mem_ref_t,
                              const will_range_t *, unsigned count, void *out,
                              uint32_t capacity, uint16_t timeout_ms,
                              will_wdsm_done_t, void *);
/* Synchronous local copies, byte offsets relative to the object. No implicit
 * migration. BUSY while frozen, REJECTED for a non-owner, NOT_FOUND if RAM
 * was lost. Caller buffers are borrowed for this call only. */
will_status_t will_mem_read(will_wdsm_memory_t *, will_mem_ref_t,
                            uint32_t offset, void *out, uint32_t size);
/* Writes require the current leader and the locally reachable members at
 * their installed epochs to meet the view's readiness policy. */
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


/* Install the notification callback before creating application workers. */
void will_wdsm_set_wake(will_wdsm_memory_t *, void (*wake)(void *), void *ctx);
uint64_t will_wdsm_deadline_ms(const will_wdsm_memory_t *);
#endif
