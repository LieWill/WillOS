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
} will_telemetry_snapshot_t;

bool will_telemetry_sample(const will_runtime_t *, will_telemetry_snapshot_t *);
int will_telemetry_csv(char *, size_t, uint64_t now_ms, const will_telemetry_snapshot_t *);
