#pragma once
#include "willos/wcode/catalog.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#define WILL_WCODE_DMA_STATS_VERSION 1
#if (defined(CONFIG_WILL_WCODE_ASYNC_DMA) && CONFIG_WILL_WCODE_ASYNC_DMA) || defined(WILL_WCODE_DMA_TEST)
#define WILL_WCODE_DMA_ENABLED 1
#else
#define WILL_WCODE_DMA_ENABLED 0
#endif

enum {
#if (defined(CONFIG_WILL_C61_MMU_16K) && CONFIG_WILL_C61_MMU_16K) || defined(WILL_WCODE_MMU16_TEST)
    WILL_CODE_BASE = 0x42780000,
    WILL_CODE_SIZE = 16384,
    WILL_CODE_SLOTS = 60,
#else
    WILL_CODE_BASE = 0x43e00000,
    WILL_CODE_SIZE = 65536,
    WILL_CODE_SLOTS = 15,
#endif
    WILL_CODE_INDEX_BYTES = 65536,
    WILL_CODE_STORAGE_BYTES = WILL_CODE_INDEX_BYTES + WILL_CODE_SLOTS * WILL_CODE_SIZE
};
typedef struct {
    will_code_unit_t unit; /* byte_size is wire length; digest covers full
                              zero-padded page */
    uint8_t layout[32];
} will_code_page_t;
typedef struct {
    uint32_t id, page_id, offset, version;
} will_code_entry_t;
typedef struct {
    const will_code_page_t *pages;
    const will_code_entry_t *entries;
    unsigned count, functions;
} will_code_manifest_t;
will_status_t will_wcode_manifest_validate(const will_code_manifest_t *);
enum { WILL_CODE_MANIFEST_FOOTER_V3=3, WILL_CODE_FOOTER_SLOTS=64 };
/* Separate opt-in manifest wrapper preserves old manifest ABI/initializers.
 * The canonical SHA covers ordered page identities (including padded SHA and
 * build ID) and entries, not the Catalog's effective-byte SHA domain. */
typedef struct {
    const will_code_manifest_t *manifest;
    uint32_t format;
    uint8_t sha256[32];
} will_code_footer_manifest_t;
bool will_wcode_manifest_footer_digest(const will_code_manifest_t *,uint8_t out[32]);
bool will_wcode_footer_manifest_valid(const will_code_footer_manifest_t *);
/* Hash the image's wire bytes followed by zeroes through the end of the page. */
bool will_wcode_page_matches_digest(const will_code_page_t *, const void *,
                                    size_t);
typedef struct {
    void *ctx;
    bool (*read)(void *, unsigned, void *, size_t);
    bool (*write)(void *, unsigned, const void *, size_t);
    bool (*erase)(void *, unsigned, size_t);
    bool (*map_rx)(void *, unsigned, uintptr_t);
    bool (*unmap)(void *, uintptr_t);
    unsigned mappings;
    /* Optional immutable source validation and alias mapping. Both must
     * be supplied to permit registration. Never called for ordinary blobs. */
    bool (*validate_local)(void *, const void *, size_t);
    bool (*map_local_rx)(void *, const void *, size_t, uintptr_t);
} will_code_backend_t;
typedef struct {
    uint64_t faults, mapping_hits, flash_hits, downloads, bytes, corrupt,
        evictions, unmaps, recovered, writes, erases;
    /* Cumulative wall-clock phase times (us). For async, pull_us includes
     * the in-flight interval; pull_wait_us counts only begin/finish calls.
     * pipeline_window_us measures potential overlap, not radio activity.
     * pipeline_pages counts committed cold installs; pipeline_fallbacks
     * counts requested async installs using the sequential path. */
    uint64_t pull_us, erase_us, write_us, verify_us, commit_us, map_us;
    uint64_t pull_wait_us, pipeline_window_us, pipeline_pages, pipeline_fallbacks;
    /* Attempted data-region backend write calls/bytes/time, not NOR program
     * commands. Source classes refer to the actual backend argument. */
    uint64_t program_calls, program_bytes, program_us;
    uint64_t program_internal_bytes, program_external_bytes, program_unknown_bytes;
    uint64_t bounce_bytes, bounce_fallbacks;
#if WILL_WCODE_DMA_ENABLED
    /* Only compiled into the opted-in profile. Counts real accepted and
     * completed copies, not requests for DMA. fallback_bytes is CPU-staged
     * bounce payload; a timed-out transfer is never written to Flash. */
    uint64_t dma_eligible, dma_submitted, dma_completed, dma_bytes;
    uint64_t dma_fallback_bytes, dma_timeouts, dma_setup_failures,
        dma_submit_failures, dma_wait_us;
#endif
    /* Background erase units succeeded, elapsed time including failures,
     * completed tokens, spent tokens, discarded tokens and failed commands. */
    uint64_t preerase_units, preerase_us, preerase_prepared, preerase_used,
        preerase_discarded, preerase_failed;
    /* Slow lookup and lazy fault path only, after an optional untimed
     * mapped-hit probe. Verified resident mappings update mapping_hits,
     * but incur no timer reads. Fault total includes slow-path errors;
     * plan_wait_us is the lazy planner/fallback on a verified miss. */
    uint64_t lookup_us, plan_wait_us, fault_total_us, background_us;
    uint64_t read_errors, hash_errors, erase_sector_count, erase_page_count;
    uint64_t install_success_count, install_failure_count;
    uint32_t min_internal_free, min_largest_internal;
    uint64_t local_xip_maps, local_xip_hits;
    /* Footer opt-in: startup read+verification wall time; quarantine and
     * canonical duplicate conflict counts are current, not cumulative.
     * commit_us covers the complete install primitive and write_us is a
     * subset (its physical backend write calls). */
    uint64_t footer_scan_us, footer_read_us;
    unsigned footer_slots, footer_quarantined, footer_conflict_count;
    unsigned footer_scanned_slots, footer_free_slots, footer_live_slots,
        footer_retired_slots, footer_duplicate_slots, footer_pending_slots;
    uint64_t footer_reclaims, footer_lru_evictions;
} will_code_stats_t;
typedef struct {
    unsigned write_quantum; /* Zero: existing write grouping; 4-byte aligned. */
    unsigned bounce_bytes;  /* Zero: no bounce; experimental 4..1024 aligned. */
    bool preerase;          /* No background work without explicit step calls. */
} will_code_write_options_t;
/* Fixed (requests=tail=0) or aligned repeated batches plus a final tail.
 * The transport must validate live limits again on each request. */
typedef struct { unsigned batch, tail, requests; } will_code_pull_plan_t;
will_code_pull_plan_t will_wcode_plan_page(unsigned bytes, unsigned max_batch,
    unsigned single_payload, unsigned stride, unsigned rpc_hdr, bool enable);
unsigned will_wcode_plan_length(const will_code_pull_plan_t *, unsigned bytes,
                                unsigned offset);
typedef struct will_code_space will_code_space_t;
/* Single loader task owns all calls. Manifest and backend context are borrowed.
 * Pull may block on a separate network owner. A successful acquire pins the
 * page. */
typedef will_status_t (*will_code_pull_t)(void *, const will_code_page_t *,
                                          unsigned, void *, unsigned);
/* One accepted begin owns its destination until finish returns, including
 * errors. A rejected begin owns nothing. Both run in the single loader
 * task; the transport may progress on its separate network owner. */
typedef struct {
    will_status_t (*begin)(void *, const will_code_page_t *, unsigned, void *, unsigned);
    will_status_t (*finish)(void *);
} will_code_pull_async_t;
typedef unsigned (*will_code_batch_t)(void *, const will_code_page_t *);
typedef will_code_pull_plan_t (*will_code_plan_t)(void *, const will_code_page_t *, bool);
typedef struct {
    will_code_pull_t pull;
    will_code_pull_async_t async_pull;
    will_code_batch_t batch;
    will_code_plan_t planner;
    will_code_write_options_t io;
    void *ctx;
    const will_code_footer_manifest_t *footer_manifest; /* optional production pack */
    bool footer_lazy_blank_scan; /* unverified FF tails remain unavailable */
    bool footer_read_only; /* explicitly bound Footer, no pull/program/erase */
    /* Optional owner-driven whole-page transfer. It owns destination until
     * return, even on error, and resolves live chunk limits on the owner. */
    will_status_t (*whole_pull)(void *, const will_code_page_t *, void *, unsigned);
    /* Optional loader scope admission (once per scope, never per call).
     * Network-backed runtime installs its application-task/owner guard. */
    bool (*scope_allowed)(void *ctx);
} will_wcode_loader_config_t;
/* Resolve the network plan only on a verified miss. */
will_status_t will_wcode_acquire_lazy(will_code_space_t *, uintptr_t,
                                      const will_wcode_loader_config_t *);
will_code_space_t *will_wcode_open(const will_code_manifest_t *,
                                   will_code_backend_t);
/* Same production centralized-index geometry and commit format, restricted
 * to an explicitly allocated physical subregion of INDEX_BYTES + slots*PAGE.
 * At least 2 slots, one spare retained. Caller owns exclusive NOR backend. */
will_code_space_t *will_wcode_open_index_region(const will_code_manifest_t *,
                                               will_code_backend_t,unsigned slots);
/* Explicit experimental format. Caller MUST provide a distinct raw NOR
 * backend of slots*16KiB, offset zero at the first isolated slot, exclusive
 * owner and trusted immutable manifest. No central-index migration or
 * auto-selection; unsupported at 64KiB. Startup scans all slots, preserves
 * unknown/partial/duplicate ones without erasing. Full => BUSY. Explicit
 * unpinned eviction retires marker before erasing; conflicted duplicates
 * require offline management and cannot be evicted. No automatic preerase,
 * DMA or async-only pull in this format. */
will_code_space_t *will_wcode_open_footer(const will_code_manifest_t *,
                                         will_code_backend_t,unsigned slots);
/* Production policy: 64 physical slots for a dedicated 1MiB backend (smaller
 * slots allowed in host models). Read-only scan, one shadow spare, LRU
 * unpinned retirement only after new install verifies, known safe duplicate
 * and retired reclamation. Old index magic -> STALE, incompatible manifest
 * -> INVALID; unknown/foreign/torn bytes never automatically erased. */
will_code_space_t *will_wcode_open_footer_lru(const will_code_footer_manifest_t *,
    will_code_backend_t,unsigned slots,will_status_t *error);
/* Metadata-first scan: only tail-all-FF candidates defer full blank proof.
 * Nonblank tails retain the full eager verification, and candidates cannot
 * be mapped, allocated, reclaimed or used as spare until verified. */
will_code_space_t *will_wcode_open_footer_lru_lazy(const will_code_footer_manifest_t *,
    will_code_backend_t,unsigned slots,will_status_t *error);
/* Explicit owner-authorized old-generation maintenance: the prior trusted
 * manifest must verify the exact physical slot; committed prior content is
 * reclaimable only after a strictly newer current page at the same VA is
 * committed and verified; already durably retired prior content is safe.
 * Unknown/torn bytes are never erased by this API. */
will_status_t will_wcode_footer_reclaim_old(will_code_space_t *,
    const will_code_footer_manifest_t *prior,unsigned slot);
/* Register a dedicated, immutable, full-page local executable image.
 * Single loader owns all calls; image must remain in trusted immutable App
 * Flash until eviction/close, and no concurrent OTA/Flash modification.
 * A rejected registration leaves the ordinary cache/pull path unchanged. */
will_status_t will_wcode_register_local_image(will_code_space_t *, will_node_id_t,
    const will_code_page_t *, const void *, size_t);
/* BUSY means pins or a quarantined DMA transaction remain. The caller
 * must retain the space and retry; nothing is freed on BUSY. */
will_status_t will_wcode_close(will_code_space_t *);
#if WILL_WCODE_DMA_ENABLED
/* Nonblocking completion/reclamation check for an execution scope that
 * would otherwise bypass acquire (or alias cleanup after a failed fault). */
will_status_t will_wcode_dma_quiesce(will_code_space_t *);
#endif
/* Loader-only experiments. NULL restores defaults. No extra task; each
 * preerase_step erases at most one 4 KiB unit. Pressure/idle pause progress;
 * loss of demand discards the token. No publication before SHA + CRC commit. */
will_status_t will_wcode_configure_io(will_code_space_t *, const will_code_write_options_t *);
will_status_t will_wcode_preerase_step(will_code_space_t *, bool demand, bool idle, bool pressure);
void will_wcode_preerase_discard(will_code_space_t *);

const will_code_page_t *will_wcode_lookup(const will_code_manifest_t *,
                                          uintptr_t);
will_status_t will_wcode_resolve(const will_code_manifest_t *, uint32_t,
                                 uint32_t, uintptr_t *);
will_status_t will_wcode_acquire_page(will_code_space_t *, uintptr_t,
                                      will_code_pull_t, void *, unsigned);
/* Optional double buffering for aligned batches; sync_pull is the fallback. */
will_status_t will_wcode_acquire_page_async(will_code_space_t *, uintptr_t,
                                            will_code_pull_t, void *, unsigned,
                                            const will_code_pull_async_t *);
will_status_t will_wcode_acquire_page_planned(will_code_space_t *, uintptr_t,
    will_code_pull_t, void *, const will_code_pull_plan_t *,
    const will_code_pull_async_t *);
will_status_t will_wcode_release_page(will_code_space_t *, uintptr_t);
will_status_t will_wcode_evict_page(will_code_space_t *, uint32_t);
will_code_stats_t will_wcode_stats(const will_code_space_t *);
/* Soft preference, bit i corresponds to virtual page i. Pins always win. */
void will_wcode_prefer(will_code_space_t *, uint32_t mask);
will_status_t will_wcode_unmap_idle(will_code_space_t *);
/* Snapshot and pin all warm mappings before a direct execution scope.
 * Caller must provide at least backend.mappings entries. */
unsigned will_wcode_pin_mapped(will_code_space_t *, uintptr_t *, unsigned);
