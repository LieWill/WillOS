#include "willos/telemetry/snapshot.h"
#include <inttypes.h>
#include <stdio.h>

static bool sample(const will_runtime_t *runtime, will_telemetry_snapshot_t *out,
                   will_wcp_stats_t *net) {
    if (!runtime || !out || !will_runtime_transport(runtime))
        return false;
    will_wcp_rpc_stats_t rpc = {0};
    will_wdsm_stats_t memory = {0};
    will_txn_t *txn = will_runtime_txn(runtime);
    will_wcp_stats(will_runtime_transport(runtime), net);
    if (will_runtime_rpc(runtime))
        will_wcp_rpc_stats(will_runtime_rpc(runtime), &rpc);
    if (will_runtime_memory(runtime))
        will_wdsm_stats(will_runtime_memory(runtime), &memory);
    *out = (will_telemetry_snapshot_t){
        .tx_frames = net->tx_frames, .retries = net->retries,
        .retry_ppm = net->tx_frames ? net->retries * 1000000 / net->tx_frames : 0,
        .rpc_ok = rpc.ok, .rpc_failed = rpc.failed, .rpc_timed_out = rpc.timed_out,
        .migrations = memory.migration_count, .max_migration_ms = memory.max_migration_ms,
        .scrub_queue_depth = memory.scrub_queue_depth, .poisoned_pages = memory.poisoned_pages,
        .commit_us = will_txn_commit_us(txn), .storage_failed = will_txn_storage_failed(txn),
        .backing_pages = memory.backing_pages, .allocated_pages = memory.allocated_pages,
        .resident_pages = memory.resident_pages, .dirty_pages = memory.dirty_pages,
        .segment_hits = memory.segment_hits, .segment_misses = memory.segment_misses,
        .segment_replacements = memory.segment_replacements,
    };
    will_txn_sync_stats(txn, &out->views);
    return true;
}

bool will_telemetry_sample(const will_runtime_t *runtime, will_telemetry_snapshot_t *out) {
    will_wcp_stats_t net = {0};
    return sample(runtime, out, &net);
}

int will_telemetry_csv(char *buffer, size_t capacity, uint64_t now_ms,
                       const will_telemetry_snapshot_t *s) {
    if (!s || !buffer || !capacity)
        return -1;
    return snprintf(buffer, capacity,
        "will_v2,%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%u,%u,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
        ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu64 ",%u,%u,%u,%u,%u,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64,
        now_ms, s->migrations, s->max_migration_ms, s->commit_us,
        (unsigned)s->scrub_queue_depth, (unsigned)s->poisoned_pages,
        s->tx_frames, s->retries, s->retry_ppm, s->rpc_ok, s->rpc_failed,
        s->rpc_timed_out, s->views.full, s->views.diff, s->views.fallback,
        s->views.bytes, (unsigned)s->storage_failed,
        (unsigned)s->backing_pages, (unsigned)s->allocated_pages,
        (unsigned)s->resident_pages, (unsigned)s->dirty_pages,
        s->segment_hits, s->segment_misses, s->segment_replacements);
}

bool will_telemetry_sample_extended(const will_runtime_t *runtime, will_telemetry_extended_t *out) {
    if (!out || !sample(runtime, &out->base, &out->net)) return false;
    will_wcp_t *net = will_runtime_transport(runtime);
    will_runtime_owner_stats(runtime, &out->owner);
    out->owner_time_ms = will_wcp_now_ms(net);
    out->state = will_runtime_state(runtime);
    return true;
}
