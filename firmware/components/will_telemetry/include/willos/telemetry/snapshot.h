#pragma once
#include "willos/runtime/transport.h"

/* Owner task only. Counters are cumulative for one runtime instance. */
typedef struct {
    uint64_t migrations, commit_us, tx_frames, retries;
    uint64_t rpc_ok, rpc_failed, rpc_timed_out;
    uint32_t max_migration_ms, retry_ppm;
    uint16_t scrub_queue_depth, poisoned_pages;
    will_member_stats_t views;
    bool storage_failed;
    uint16_t backing_pages, allocated_pages, resident_pages, dirty_pages;
    uint64_t segment_hits, segment_misses, segment_replacements;
} will_telemetry_snapshot_t;

bool will_telemetry_sample(const will_runtime_t *, will_telemetry_snapshot_t *);
int will_telemetry_csv(char *, size_t, uint64_t now_ms, const will_telemetry_snapshot_t *);

/* Versioned local phase snapshots. Owner task only. Full transport counters are
 * cumulative and queue peaks are lifetime peaks, not per-operation maxima. */
typedef struct {
    will_telemetry_snapshot_t base;
    will_wcp_stats_t net;
    will_runtime_owner_stats_t owner;
    uint64_t owner_time_ms;
    will_runtime_state_t state;
} will_telemetry_extended_t;
bool will_telemetry_sample_extended(const will_runtime_t *, will_telemetry_extended_t *);
