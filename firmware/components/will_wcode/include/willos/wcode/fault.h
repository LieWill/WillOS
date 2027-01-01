#pragma once
#include "willos/wcode/stub.h"
#ifdef CONFIG_WILL_CODE_FAULT
bool will_wcode_faultable(void);
/* Scope-order interlock for the C61 WDSM data-fault scope. Claim the
 * prospective scope before checking the other; only data-outer/code-inner
 * on the same worker is supported. This is not an authorization to access
 * arbitrary page addresses. */
bool will_wcode_execution_active_here(void);
bool will_wcode_scope_idle(void);
bool will_wcode_data_fault_allowed_here(void);
/* One exact registered entry in the active loader manifest. The body and any
 * fault wait run in the worker, not the ISR. No replay after entering body. */
will_status_t will_wcode_controlled_call(const will_code_manifest_t *,
                                         uint32_t id, uint32_t version,
                                         will_wcode_stub_body_t, void *ctx);
/* Use only on a worker with an internal stack. Single execution scope.
 * The pull callback runs in task context with interrupts enabled. */
will_status_t will_wcode_start(const will_code_manifest_t *, will_code_pull_t,
                               void *);
/* Optional per-page transport limit, called in the loader task. Return zero
 * when unavailable to retain the default 4096-byte batch. */
will_status_t will_wcode_start_with_batch(const will_code_manifest_t *,
                                          will_code_pull_t, void *,
                                          will_code_batch_t);
/* Optional bounded receive/write pipeline. The callback pair is copied;
 * legacy callers retain the serial pull path and PSRAM shortage falls back. */
will_status_t will_wcode_start_with_pipeline(const will_code_manifest_t *,
                                          will_code_pull_t, void *,
                                          will_code_batch_t,
                                          const will_code_pull_async_t *);
/* Explicit opt-in planner; NULL preserves the existing fixed-batch path. */
/* io is explicit. Zero io keeps the backend's native grouping. */
will_status_t will_wcode_start_configured(const will_code_manifest_t *,
                                         const will_wcode_loader_config_t *);
/* Loader task only, between execution scopes. One sector per call. */
will_status_t will_wcode_background_step(bool demand, bool idle, bool pressure);
will_status_t will_wcode_start_with_plan(const will_code_manifest_t *,
    will_code_pull_t, void *, will_code_batch_t, const will_code_pull_async_t *,
    will_code_plan_t);
/* Stop producers first. Only the matching pull context is detached.
 * Retry BUSY after the active execution scope exits. */
will_status_t will_wcode_stop(void *ctx);
will_status_t will_wcode_run(uint32_t id, uint32_t version, uintptr_t arg0,
                             uintptr_t arg1, uintptr_t arg2, uint32_t *result);
will_code_stats_t will_wcode_fault_stats(void);
#endif
#ifdef CONFIG_WILL_CODE_TRAP
/* Transparent hardware instruction paging, for a single controlled task.
 * The immutable, active manifest plus exact function id, version and ABI
 * authorize a borrowed entry PC. body runs INSIDE the scope; it may cast
 * that entry to its declared ABI and call it repeatedly, directly, with
 * no per-call pager. The PC must not escape via memory, another task,
 * a returned pointer, interrupts or callbacks surviving body. Application
 * code and its reachable call tree must obey the packer's control-flow-only
 * cross-page contract. A concurrent scope returns BUSY, never replaces a
 * live execution/return page. A fault failure is returned without replay.
 * The manifest is borrowed and immutable for the loader's lifetime.
 * No arbitrary-address or persistent raw-pointer API is provided. */
will_status_t will_wcode_execute_scope(const will_code_manifest_t *,
    uint32_t id, uint32_t version, uint32_t abi, will_wcode_stub_body_t body,
    void *ctx);
/* Diagnostic snapshot on the current ACTIVE worker only. Never part of
 * a direct call path: sample outside a timed sequence. hardware_faults is
 * the actual guard exceptions handled in this scope, not acquire hits. */
bool will_wcode_scope_snapshot(will_code_stats_t *paging,
                                unsigned *hardware_faults);
/* Explicit isolated Footer loader. The loader itself resolves and binds a
 * dedicated will_code_footer data partition and 16KiB aligned region;
 * one partition object serves reads, writes, erases and executable mappings.
 * No caller-provided physical address or raw hardware callbacks. The named
 * C61 fixture has a compile-time exact scratch-only exception. Existing
 * zero guard is read-only. Never automatically selects old cache/index. */
will_status_t will_wcode_start_footer_partition(const will_code_manifest_t *,
    const will_wcode_loader_config_t *,const char *partition_label,
    unsigned offset,unsigned slots,bool allow_erase);
/* Benchmark-only counterpart of bounded centralized index storage. Normal
 * builds do not authorize an experimental scratch region. */
will_status_t will_wcode_start_index_partition(const will_code_manifest_t *,
    const will_wcode_loader_config_t *,const char *partition_label,
    unsigned offset,unsigned slots);
/* Explicit production Footer wrapper/partition. Dedicated real 1MiB/64
 * slots, no arbitrary map addresses. Test build may authorize one named
 * isolated scratch region. */
will_status_t will_wcode_start_footer_lru_partition(const will_code_footer_manifest_t *,
    const will_wcode_loader_config_t *,const char *partition_label);
will_status_t will_wcode_footer_evict_cached_page(uint32_t id);
will_status_t will_wcode_footer_reclaim_prior(const will_code_footer_manifest_t *,unsigned slot);
typedef struct {unsigned program_calls,program_bytes,erase_calls,erase_sectors;
    uint64_t program_us,erase_us,read_us,max_io_us;
} will_code_footer_storage_stats_t;
/* Single loader between execution scopes, counters since this open. */
bool will_wcode_footer_storage_stats(will_code_footer_storage_stats_t *);
/* Explicit opt-in for trusted code only. No cross-page data references or
 * escaped pointers into code pages anywhere in the reachable call tree. */
will_status_t will_wcode_run_replaceable(uint32_t, uint32_t, uintptr_t, uintptr_t, uintptr_t, uint32_t *);
#endif
#ifdef CONFIG_WILL_CODE_TRAP_PROBE
will_status_t will_wcode_probe_trap(uintptr_t pc);
#endif
