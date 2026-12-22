#include "runtime_probe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "willos/runtime/transport.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

enum {
    PH_CLAIM = 1,
    PH_FETCH,
    PH_MODIFY,
    PH_RESOURCES,
    PH_SPAWN,
    PH_REPEAT,
    PH_QUERY,
    PH_REAP,
    PH_RELEASE,
    PH_DONE,
};

typedef struct {
    will_runtime_t *runtime;
    will_node_id_t local, master, worker;
    uint8_t phase;
    uint64_t now, started, retry;
    will_epoch_t worker_epoch;
    will_local_thread_t thread;
    bool pending, passed, finished;
    will_mem_ref_t ref;
} probe_t;

static atomic_uint runs;
static const will_range_t changed = {69, 4};
static const uint8_t value[] = {7, 11, 13, 17};

static uint32_t double_u32(will_sched_control_t *control, const uint8_t *args,
                           size_t size) {
    if (size != 4 || !will_sched_checkpoint(control))
        return 0;
    atomic_fetch_add(&runs, 1);
    return 2u * (uint32_t)will_wcp_read_le(args, 4);
}

static const will_dthread_entry_t entry = {
    .id = 100,
    .version = 1,
    .resources = {.stack_bytes = 3072, .max_load_permille = 1000},
    .execute = double_u32,
};

static void finish(probe_t *probe, bool pass, int reason) {
    if (probe->finished)
        return;
    probe->finished = true;
    probe->passed = pass;
    printf("runtime,result,%u,%s,%u,%d,%" PRIu64 "\n", probe->local,
           pass ? "PASS" : "FAIL", probe->phase, reason,
           probe->now - probe->started);
}

static void page_result(will_status_t status, will_page_id_t page, void *ctx) {
    probe_t *probe = ctx;
    probe->pending = false;
    if (page != 0) {
        finish(probe, false, WILL_ERR_INVALID);
    } else if (status == WILL_OK) {
        if (probe->phase == PH_CLAIM)
            probe->phase = PH_FETCH;
        else if (probe->phase == PH_FETCH)
            probe->phase = PH_MODIFY;
        else
            probe->phase = PH_DONE;
    } else if (status == WILL_ERR_BUSY || status == WILL_ERR_OFFLINE) {
        probe->retry = probe->now + 100;
    } else {
        finish(probe, false, status);
    }
}

static void thread_result(will_wcp_rpc_result_t rpc, const uint8_t *bytes,
                          size_t size, void *ctx) {
    probe_t *probe = ctx;
    probe->pending = false;
    will_dthread_reply_t reply;
    if (rpc != WILL_WCP_RPC_OK ||
        !will_dthread_decode(bytes, size, probe->now, &reply)) {
        finish(probe, false, rpc);
        return;
    }
    if (reply.status != WILL_OK) {
        finish(probe, false, reply.status);
        return;
    }
    switch (probe->phase) {
    case PH_RESOURCES: {
        const will_sched_candidate_t candidate = {probe->worker, true,
                                                  reply.resources};
        will_node_id_t selected;
        if (will_sched_choose(&candidate, 1, &entry.resources, probe->now, 200,
                              &selected) != WILL_OK ||
            selected != probe->worker) {
            finish(probe, false, WILL_ERR_NO_SPACE);
            return;
        }
        printf("runtime,worker_snapshot,%u,%" PRIu32 ",%" PRIu32 ",%u\n",
               probe->worker, reply.resources.free_ram,
               reply.resources.system_tasks, reply.resources.free_slots);
        break;
    }
    case PH_SPAWN:
        probe->thread = reply.thread;
        break;
    case PH_REPEAT:
        if (!probe->thread || reply.thread != probe->thread) {
            finish(probe, false, WILL_ERR_STALE);
            return;
        }
        break;
    case PH_QUERY:
        if (reply.state == WILL_THREAD_RUNNING) {
            probe->retry = probe->now + 50;
            return;
        }
        if (reply.state != WILL_THREAD_COMPLETE || reply.result != 84) {
            finish(probe, false, WILL_ERR_REJECTED);
            return;
        }
        printf("runtime,thread_result,%u,%" PRIu32 ",%" PRIu32 "\n",
               probe->worker, reply.thread, reply.result);
        break;
    case PH_REAP:
        if (reply.thread != probe->thread || reply.result != 84) {
            finish(probe, false, WILL_ERR_STALE);
            return;
        }
        break;
    default:
        finish(probe, false, WILL_ERR_INVALID);
        return;
    }
    ++probe->phase;
}

static void worker_tick(probe_t *probe, const will_page_entry_t *page) {
    will_wdsm_memory_t *memory = will_runtime_memory(probe->runtime);
    will_status_t status;
    switch (probe->phase) {
    case PH_CLAIM:
        if (page->state != WILL_PAGE_FREE)
            return;
        status =
            will_mem_alloc(memory, 513, &probe->ref, 5000, page_result, probe);
        break;
    case PH_FETCH:
        if (!atomic_load(&runs) || page->state != WILL_PAGE_OWNED ||
            page->owner != probe->master)
            return;
        status = will_mem_acquire(memory, probe->ref, 5000, page_result, probe);
        break;
    case PH_MODIFY: {
        uint8_t copy[513];
        status = will_mem_read(memory, probe->ref, 0, copy, sizeof(copy));
        if (status != WILL_OK) {
            finish(probe, false, status);
            return;
        }
        for (unsigned i = 0; i < sizeof(copy); i++) {
            uint8_t expected =
                i >= changed.offset && i < changed.offset + changed.length
                    ? value[i - changed.offset]
                    : 0;
            if (copy[i] != expected) {
                finish(probe, false, WILL_ERR_REJECTED);
                return;
            }
        }
        puts("runtime,wdsm_migration,verified");
        probe->phase = PH_RELEASE;
        return;
    }
    case PH_RELEASE:
        status = will_mem_free(memory, probe->ref, 5000, page_result, probe);
        break;
    case PH_DONE:
        finish(probe,
               atomic_load(&runs) == 1 && page->state == WILL_PAGE_FREE &&
                   page->generation == 2,
               0);
        return;
    default:
        return;
    }
    if (status == WILL_OK)
        probe->pending = true;
    else if (status == WILL_ERR_BUSY || status == WILL_ERR_OFFLINE)
        probe->retry = probe->now + 100;
    else
        finish(probe, false, status);
}

static void master_tick(probe_t *probe, const will_page_entry_t *page) {
    will_wdsm_memory_t *memory = will_runtime_memory(probe->runtime);
    if (probe->phase == PH_RELEASE) {
        if (page->state == WILL_PAGE_FREE && page->generation == 2)
            finish(probe, true, 0);
        return;
    }
    will_status_t status = WILL_OK;
    switch (probe->phase) {
    case PH_FETCH:
        if (page->state != WILL_PAGE_OWNED || page->owner != probe->worker)
            return;
        probe->ref = (will_mem_ref_t){0, page->generation};
        status = will_mem_acquire(memory, probe->ref, 5000, page_result, probe);
        break;
    case PH_MODIFY:
        status = will_mem_write(memory, probe->ref, changed.offset, value,
                                sizeof(value));
        if (status != WILL_OK)
            finish(probe, false, status);
        else
            probe->phase = PH_RESOURCES;
        return;
    default: {
        const uint8_t args[] = {42, 0, 0, 0};
        will_dthread_operation_t op =
            probe->phase == PH_RESOURCES ? WILL_DTHREAD_RESOURCES
            : probe->phase == PH_QUERY   ? WILL_DTHREAD_QUERY
            : probe->phase == PH_REAP    ? WILL_DTHREAD_REAP
                                         : WILL_DTHREAD_CREATE;
        const will_member_view_t *view = will_runtime_members(probe->runtime);
        if (!probe->worker_epoch)
            probe->worker_epoch = view->epoch[probe->worker];
        will_wcp_status_t sent = will_runtime_thread(
            probe->runtime, probe->worker, probe->worker_epoch, op,
            op == WILL_DTHREAD_RESOURCES ? 0 : 1,
            op == WILL_DTHREAD_CREATE ? entry.id : 0,
            op == WILL_DTHREAD_CREATE ? entry.version : 0,
            op == WILL_DTHREAD_CREATE ? args : NULL,
            op == WILL_DTHREAD_CREATE ? sizeof(args) : 0, 3000, thread_result,
            probe);
        if (sent != WILL_WCP_OK) {
            finish(probe, false, sent);
            return;
        }
        break;
    }
    }
    if (status == WILL_OK)
        probe->pending = true;
    else
        finish(probe, false, status);
}

static void tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)net;
    probe_t *probe = ctx;
    probe->now = now;
    will_runtime_update(probe->runtime, now);
    if (!probe->started)
        probe->started = now;
    if (probe->finished)
        return;
    if (now - probe->started > 90000) {
        finish(probe, false, WILL_ERR_TIMEOUT);
        return;
    }
    if (probe->pending || now < probe->retry ||
        will_runtime_state(probe->runtime) != WILL_RUNTIME_ACTIVE)
        return;
    will_page_entry_t page;
    if (will_gaddr_query(will_runtime_addresses(probe->runtime), 0, &page) !=
        WILL_OK)
        return;
    if (probe->local == probe->master)
        master_tick(probe, &page);
    else if (probe->local == probe->worker)
        worker_tick(probe, &page);
    else if (page.state == WILL_PAGE_FREE && page.generation == 2)
        finish(probe, true, 0);
}

void bench_runtime(const bench_profile_t *profile) {
    probe_t probe = {.local = profile->wcp.local_id, .master = profile->master};
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (id != profile->master && (profile->roster & will_member_bit(id))) {
            probe.worker = id;
            break;
        }
    static const uint8_t builtin_id[] = "will_bench_double_u32_builtin_v1";
    will_code_unit_t unit = {
        .id = 1,
        .version = 1,
        .abi = 1,
        .provider = probe.worker,
        .byte_size = sizeof(builtin_id),
        .build_id = {1},
    };
    if (mbedtls_sha256(builtin_id, sizeof(builtin_id), unit.sha256, 0))
        return;
    const will_code_function_t function = {
        .id = entry.id, .unit = unit.id, .symbol = "double_u32"};
    const will_code_catalog_t catalog = {&unit, &function, 1, 1};
    const will_runtime_config_t config = {
        .network = profile->wcp,
        .master = profile->master,
        .roster = profile->roster,
        .page_size = 4096,
        .job_priority = 3,
        .catalog = &catalog,
        .entries = &entry,
        .entry_count = probe.local == probe.worker ? 1 : 0,
    };
    probe.phase = probe.local == probe.worker ? PH_CLAIM : PH_FETCH;
    probe.runtime = will_runtime_open(&config);
    if (!probe.runtime) {
        finish(&probe, false, WILL_ERR_IO);
        return;
    }
    while (will_wcp_espnow_step(will_runtime_transport(probe.runtime), tick,
                                &probe))
        ;
    finish(&probe, false, WILL_ERR_IO);
    while (will_runtime_close(probe.runtime) == WILL_ERR_BUSY)
        vTaskDelay(1);
}
