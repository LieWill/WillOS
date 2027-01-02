#include "willos/dsync/dsync.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/wcp_adapter.h"
#include <stdlib.h>
#include <stdatomic.h>

typedef struct {
    will_runtime_action_t run;
    void *ctx;
} action_t;
enum { ACTION_COUNT = 8, POST_CLOSED = 0x10000 };

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/wcode/fault.h"
#else
#include <threads.h>
#endif

enum service {
    SERVICE_TXN,
    SERVICE_ADDRESS,
    SERVICE_MEMORY,
    SERVICE_RPC,
    SERVICE_THREADS,
    SERVICE_CODE,
    SERVICE_ACTIONS,
    SERVICE_COUNT,
};
#define READY(service) (1u << (service))
_Static_assert((unsigned)SERVICE_COUNT == (unsigned)WILL_RUNTIME_SERVICE_COUNT, "owner telemetry order");
enum {
    TRANSPORT_SERVICES = READY(SERVICE_TXN) | READY(SERVICE_ADDRESS) |
                         READY(SERVICE_MEMORY) | READY(SERVICE_RPC) |
                         READY(SERVICE_THREADS)
};

struct will_runtime {
    atomic_uint dirty;
    uint32_t transport_progress;
    unsigned cursor;
    bool control_budget, dynamic_control_budget, scan_all_deadlines, due_hint_valid;
    atomic_bool owner_self_wake_elision;
    uint32_t due_hint_progress;
    uint64_t due_hint[SERVICE_COUNT];
    will_runtime_owner_stats_t owner_stats;
    atomic_bool stopping;
#ifdef ESP_PLATFORM
    TaskHandle_t owner;
    QueueHandle_t actions;
    atomic_uint posting;
#else
    thrd_t owner;
    mtx_t queue_lock;
    atomic_uint queued;
    unsigned head, tail;
    action_t actions[ACTION_COUNT];
#endif
    will_wcp_t *net;
    will_txn_t *txn;
    will_sched_t *scheduler;
    will_gaddr_space_t *addresses;
    will_wdsm_memory_t *memory;
    will_dthread_service_t *threads;
    will_offload_t *offload;
    will_dsync_t *sync;
    will_dthread_completion_v2_t completed_v2;
    will_wcp_rpc_t *rpc;
    will_wcode_wcp_t *code;
    will_runtime_completion_t completed;
    void *completion_ctx;
};

static bool peer_current(const will_runtime_t *r, uint8_t peer,
                         const will_wcp_node_status_t *node) {
    if (r->stopping || !node->online || !will_txn_view_ready(r->txn))
        return false;
    const will_member_view_t *view = will_txn_view(r->txn);
    uint8_t local = will_wcp_local_id(r->net);
    will_node_mask_t participants = will_txn_participants(r->txn);
    return (participants & will_member_bit(local)) &&
           (participants & will_member_bit(peer)) &&
           view->epoch[local] == will_wcp_epoch(r->net) &&
           view->epoch[peer] == node->epoch;
}

static bool peer_ready(const will_runtime_t *r, uint8_t peer) {
    will_wcp_node_status_t node;
    return r && will_wcp_node_status(r->net, peer, &node) &&
           peer_current(r, peer, &node);
}

static bool routed_peer_ready(void *ctx, uint8_t peer) {
    return peer_ready(ctx, peer);
}

static will_status_t apply_read(void *ctx, uint64_t address, uint32_t generation,
                                const will_rpc_apply_t *request, uint8_t *scratch) {
    will_runtime_t *r = ctx;
    if (will_txn_peer_pages(r->txn) && !will_mem_peer_online(r->memory)) return WILL_ERR_OFFLINE;
    will_page_id_t page;
    uint32_t delta;
    if (!will_gaddr_locate(r->addresses, address, &page, &delta) || delta)
        return WILL_ERR_INVALID;
    will_page_entry_t entry;
    will_status_t status = will_gaddr_query(r->addresses, page, &entry);
    if (status)
        return status;
    if (entry.generation != generation || entry.ownership != request->ownership ||
        entry.owner != will_wcp_local_id(r->net) || entry.state != WILL_PAGE_OWNED)
        return WILL_ERR_STALE;
    will_mem_ref_t ref = {address, generation};
    status = will_mem_read(r->memory, ref, request->offset, scratch, request->length);
    return status == WILL_ERR_INVALID ? WILL_ERR_REJECTED : status;
}

static will_status_t apply_write(void *ctx, uint64_t address, uint32_t generation,
                                 const will_rpc_apply_t *request,
                                 const uint8_t *scratch) {
    will_runtime_t *r = ctx;
    if (will_txn_peer_pages(r->txn) && !will_mem_peer_online(r->memory)) return WILL_ERR_OFFLINE;
    will_mem_ref_t ref = {address, generation};
    return will_mem_write(r->memory, ref, request->offset, scratch, request->length);
}

will_wcp_status_t will_runtime_apply(will_runtime_t *r,
                                     const will_apply_request_t *q, bool query,
                                     uint32_t timeout, will_wcp_rpc_done_t done,
                                     void *ctx) {
    if (!r || !r->rpc || !q || !q->request || !q->owner_epoch || !q->length ||
        q->length > 4096)
        return WILL_WCP_INVALID;
    will_wcp_node_status_t node;
    if (r->stopping ||
        !will_wcp_node_status(r->net, q->owner, &node) || !node.online ||
        node.epoch != q->owner_epoch ||
        (!query && (!peer_current(r, q->owner, &node) ||
         (will_txn_peer_pages(r->txn) && !will_mem_peer_online(r->memory)))))
        return WILL_WCP_OFFLINE;
    const will_rpc_apply_t request = {
        .owner_epoch = q->owner_epoch, .request = q->request,
        .ownership = q->ownership, .offset = q->offset, .length = q->length,
        .function = q->function, .version = q->version, .argument = q->argument,
    };
    return will_wcp_rpc_apply(r->rpc, q->owner, q->ref.address,
                              q->ref.generation, &request, query, timeout,
                              done, ctx);
}

static will_wcp_rpc_result_t run_task(void *ctx, will_wcp_type_t op,
                                      uint8_t peer, uint64_t object,
                                      uint32_t version, const uint8_t *input,
                                      size_t size, uint8_t *out,
                                      size_t capacity, size_t *length) {
    will_runtime_t *runtime = ctx;
    if (runtime->stopping)
        return WILL_WCP_RPC_DENIED;
    if (input && size && input[0] == 2)
        return will_offload_provider(runtime->offload, peer, object, version,
                                     input, size, out, capacity, length);
    if (!runtime->threads)
        return WILL_WCP_RPC_DENIED;
    return will_dthread_provider(runtime->threads, op, peer, object, version,
                                 input, size, out, capacity, length);
}

static will_wcp_rpc_result_t provide_code(
    void *ctx, will_wcp_type_t op, uint8_t peer, uint64_t object,
    uint32_t version, const uint8_t *in, size_t size, uint8_t *out,
    size_t capacity, size_t *length) {
    will_runtime_t *runtime = ctx;
    return will_wcode_wcp_provide(runtime->code, op, peer, object, version, in,
                                 size, out, capacity, length);
}

static size_t code_reply_size(void *ctx, uint8_t peer, uint64_t object, uint32_t version,
                              const uint8_t *in, size_t size) {
    will_runtime_t *runtime=ctx;
    return will_wcode_wcp_reply_size(runtime->code,peer,object,version,in,size);
}

static bool completed(will_wcp_t *net, const will_wcp_message_t *msg,
                      void *ctx) {
    will_runtime_t *runtime = ctx;
    will_wcp_node_status_t node;
    will_local_thread_t thread;
    will_local_state_t state;
    uint32_t result;
    if (!will_wcp_node_status(net, msg->peer, &node) ||
        !peer_current(runtime, msg->peer, &node))
        return false;
    if (msg->data && msg->length && msg->data[0] == 2)
        return will_offload_notify(runtime->offload, msg, node.epoch,
                                   runtime->completed_v2,
                                   runtime->completion_ctx);
    if (!will_dthread_decode_completion(msg, &thread, &state, &result))
        return false;
    if (runtime->completed)
        runtime->completed(runtime->completion_ctx, msg->peer, node.epoch,
                           msg->transaction, thread, state, result);
    return true;
}

static bool native_owner(const will_runtime_t *runtime) {
#ifdef ESP_PLATFORM
    return !xPortInIsrContext() && runtime->owner == xTaskGetCurrentTaskHandle();
#else
    return thrd_equal(runtime->owner, thrd_current());
#endif
}

static void mark_ready(will_runtime_t *runtime, unsigned services) {
    atomic_fetch_or(&runtime->dirty, services);
    /* Only the same native owner can elide its own wake: it cannot be
     * asleep here, and prepare_wait rechecks the published dirty bits.
     * The atomic option is just an advisory fast-path gate for outsiders;
     * only the native owner can mutate its statistics. ISR and worker
     * wakes are unchanged, and disabled mode avoids the task lookup. */
    if (atomic_load_explicit(&runtime->owner_self_wake_elision, memory_order_relaxed) &&
        native_owner(runtime) && !atomic_load(&runtime->stopping)) {
        ++runtime->owner_stats.self_wakes_elided;
        return;
    }
#ifdef ESP_PLATFORM
    will_wcp_espnow_wake();
#endif
}

static void code_ready(void *ctx) {
    mark_ready(ctx, READY(SERVICE_CODE));
}

static void memory_ready(void *ctx) {
    mark_ready(ctx, READY(SERVICE_MEMORY) | READY(SERVICE_TXN));
}

static void threads_ready(void *ctx) {
    will_runtime_t *r = ctx;
    if (!atomic_load(&r->stopping))
        mark_ready(r, READY(SERVICE_THREADS));
}

will_runtime_t *will_runtime_open(const will_runtime_config_t *config) {
    will_runtime_t *runtime = calloc(1, sizeof(*runtime));
    if (!runtime)
        return NULL;
    atomic_init(&runtime->dirty, 0);
    atomic_init(&runtime->owner_self_wake_elision, false);
    atomic_init(&runtime->stopping, false);
#ifdef ESP_PLATFORM
    runtime->owner = xTaskGetCurrentTaskHandle();
    atomic_init(&runtime->posting, 0);
    if (config) {
        runtime->actions = xQueueCreate(ACTION_COUNT, sizeof(action_t));
        if (!runtime->actions) {
            free(runtime);
            return NULL;
        }
    }
#endif
#ifndef ESP_PLATFORM
    runtime->owner = thrd_current();
    atomic_init(&runtime->queued, 0);
    if (mtx_init(&runtime->queue_lock, mtx_plain) != thrd_success) {
        free(runtime);
        return NULL;
    }
#endif
    runtime->scheduler = will_sched_create();
    if (!runtime->scheduler)
        goto rollback;
    if (!config)
        return runtime;
    runtime->scan_all_deadlines = config->scan_all_deadlines;
    will_sched_set_wake(runtime->scheduler, threads_ready, runtime);
    will_wcp_config_t net = config->network;
    runtime->control_budget = net.control_guard_ms != 0;
    if (!will_member_configure_mesh(&net, config->master, config->roster) ||
        (config->entry_count && !config->catalog))
        goto rollback;
    runtime->net = will_wcp_create(&net);
    const will_wcode_wcp_config_t code = {
        .catalog = config->catalog, .pages = config->pages,
        .code = config->code, .images = config->images,
        .code_count = config->code_count, .image_count = config->image_count,
        .peer_ready = routed_peer_ready, .wake = code_ready, .ctx = runtime,
        .observed = config->code_observed, .observer_ctx = config->code_observer_ctx,
    };
    runtime->code = will_wcode_wcp_create(runtime->net, &code);
    if (!runtime->code || will_wcp_start(runtime->net) != WILL_WCP_OK)
        goto rollback;
    if (config->enable_sync && !(runtime->sync = will_dsync_open(runtime->net)))
        goto rollback;
    const will_txn_config_t txn_config = {.master = config->master,
                                          .roster = config->roster};
    runtime->txn = config->open_transactions
                       ? config->open_transactions(runtime->net, config->master,
                                                   config->roster)
                       : will_txn_create(runtime->net, &txn_config);
    if (!runtime->txn ||
        (config->quorum && !will_txn_set_policy(runtime->txn, WILL_MEMBER_QUORUM)))
        goto rollback;
    if(config->transparent_peer_pages &&
       (!config->peer_pages || config->fixed_window || !config->base ||
        config->base%UINT64_C(1048576) || config->page_size!=4096))
        goto rollback;
    if (config->peer_pages && (config->fixed_window || config->page_size != 4096 ||
        !(config->transparent_peer_pages ? will_txn_enable_transparent_peer_pages(runtime->txn)
                                         : will_txn_enable_peer_pages(runtime->txn))))
        goto rollback;
    runtime->addresses = will_gaddr_create(runtime->net, runtime->txn,
                                           config->base, config->page_size);
    if (!runtime->addresses)
        goto rollback;
    runtime->memory =
        will_wdsm_memory_create(runtime->net, runtime->txn, runtime->addresses);
    if (!runtime->memory ||
        (config->fixed_window && !will_mem_enable_window(runtime->memory)) ||
        (config->transparent_peer_pages && !will_mem_enable_peer_guarded(runtime->memory)))
        goto rollback;
    will_wdsm_set_wake(runtime->memory, memory_ready, runtime);
    runtime->completed = config->completed;
    runtime->completion_ctx = config->completion_ctx;
    if (config->entry_count) {
        runtime->threads = will_dthread_service_create(
            runtime->net, runtime->txn, runtime->scheduler, config->catalog,
            config->entries, config->entry_count, config->storage_free,
            config->job_priority);
        if (!runtime->threads)
            goto rollback;
    }
    if (config->offload) {
        runtime->offload = will_offload_open(
            runtime->net, runtime->txn, runtime->scheduler, runtime->memory,
            config->catalog, config->pages, config->offload,
            config->storage_free, config->job_priority);
        if (!runtime->offload)
            goto rollback;
        runtime->completed_v2 = config->completed_v2;
    }
    const will_wcp_providers_t providers = {
        .apply_ready = routed_peer_ready,
        .apply_service = {
            .methods = config->methods, .method_count = config->method_count,
            .read = apply_read, .write = apply_write,
        },
        .code = provide_code, .task = run_task, .ctx = runtime, .code_reply_size=code_reply_size,
    };
    runtime->rpc = will_wcp_rpc_create(runtime->net, &providers);
    if (!runtime->rpc || !will_wcp_register(runtime->net, WILL_WCP_TASK_NOTIFY,
                                            completed, runtime))
        goto rollback;
    will_wcode_wcp_bind_rpc(runtime->code, runtime->rpc);
    atomic_fetch_or(&runtime->dirty, TRANSPORT_SERVICES);
    return runtime;

rollback:
    will_runtime_close(runtime);
    return NULL;
}

will_offload_t *will_runtime_offload(will_runtime_t *r) {
    return r && !r->stopping ? r->offload : NULL;
}
will_dsync_t *will_runtime_sync(will_runtime_t *r) {
    return r && !r->stopping ? r->sync : NULL;
}
bool will_runtime_application_task(const will_runtime_t *r) {
#ifdef ESP_PLATFORM
    return r && !xPortInIsrContext() && xPortCanYield() &&
           r->owner != xTaskGetCurrentTaskHandle();
#else
    return r && !thrd_equal(r->owner, thrd_current());
#endif
}

bool will_runtime_set_control_budget(will_runtime_t *r, bool enabled) {
    if (!r || !r->net || r->stopping) return false;
#ifdef ESP_PLATFORM
    if (xPortInIsrContext() || r->owner != xTaskGetCurrentTaskHandle()) return false;
#else
    if (!thrd_equal(r->owner, thrd_current())) return false;
#endif
    r->dynamic_control_budget=enabled;
    return true;
}

bool will_runtime_set_owner_self_wake_elision(will_runtime_t *r, bool enabled) {
    if (!r || !r->net || r->stopping || !native_owner(r)) return false;
    atomic_store_explicit(&r->owner_self_wake_elision,enabled,memory_order_relaxed);
    return true;
}

typedef struct {
    unsigned limit, initial_p0;
    bool urgent;
} action_budget_t;
static action_budget_t begin_actions(will_runtime_t *r, bool legacy) {
    action_budget_t b={.limit=ACTION_COUNT};
    will_wcp_pressure_t p;
    if (!(legacy || r->dynamic_control_budget) ||
        !will_wcp_pressure_sample(r->net,&p)) return b;
    b.initial_p0=p.lane_depth[WILL_WCP_P0];
    if (r->dynamic_control_budget) {
        /* Age is a confirmed unsent P0. Mere outstanding ACK wait is not
         * an urgent short request. New actions can generate fresh P0 after
         * this snapshot; check once after two executed actions. */
        b.urgent=p.control_queued || p.oldest_p0_ms;
    } else if (legacy && (p.control_queued || b.initial_p0)) b.limit=2;
    return b;
}
static bool yield_actions(will_runtime_t *r, action_budget_t b,
                          unsigned ran, bool queued) {
    if (!r->dynamic_control_budget || ran!=2 || !queued) return false;
    will_wcp_pressure_t p;
    if (!b.urgent && (!will_wcp_pressure_sample(r->net,&p) ||
        !(p.control_queued || p.oldest_p0_ms ||
          p.lane_depth[WILL_WCP_P0]>b.initial_p0))) return false;
    ++r->owner_stats.action_pressure_yields;
    /* Remaining FIFO actions are ready; the normal owner turn flushes
     * transport before the next update. No extra notification or polling. */
    atomic_fetch_or(&r->dirty,READY(SERVICE_ACTIONS));
    return true;
}

#ifndef ESP_PLATFORM
will_status_t will_runtime_post(will_runtime_t *r, will_runtime_action_t fn,
                                void *ctx) {
    if (!r || !fn || !r->net)
        return WILL_ERR_INVALID;
    if (mtx_trylock(&r->queue_lock) != thrd_success)
        return WILL_ERR_BUSY;
    will_status_t rc = r->stopping ? WILL_ERR_CANCELLED
                       : atomic_load(&r->queued) == ACTION_COUNT ? WILL_ERR_BUSY
                                                                 : WILL_OK;
    if (rc == WILL_OK) {
        r->actions[r->tail] = (action_t){fn, ctx};
        r->tail = (r->tail + 1) % ACTION_COUNT;
        atomic_fetch_add(&r->queued, 1);
        mark_ready(r, READY(SERVICE_ACTIONS));
    }
    mtx_unlock(&r->queue_lock);
    return rc;
}
static bool host_actions(will_runtime_t *r, bool closing) {
    action_budget_t budget=closing ? (action_budget_t){.limit=ACTION_COUNT} :
                                    begin_actions(r,false);
    for (unsigned i = 0; i < budget.limit; ++i) {
        if (mtx_trylock(&r->queue_lock) != thrd_success)
            return false;
        if (!atomic_load(&r->queued)) {
            mtx_unlock(&r->queue_lock);
            break;
        }
        action_t item = r->actions[r->head];
        r->head = (r->head + 1) % ACTION_COUNT;
        atomic_fetch_sub(&r->queued, 1);
        mtx_unlock(&r->queue_lock);
        item.run(closing ? NULL : r, item.ctx);
        if (!closing) {
            ++r->owner_stats.action_runs;
            if (yield_actions(r,budget,i+1,atomic_load(&r->queued)!=0)) break;
        }
    }
    return true;
}
#else
will_status_t will_runtime_post(will_runtime_t *r, will_runtime_action_t fn,
                                void *ctx) {
    if (!r || !fn || xPortInIsrContext())
        return WILL_ERR_INVALID;
    /* Close seals admission before waiting for active queue submissions. */
    unsigned posting = atomic_load(&r->posting);
    do {
        if (posting & POST_CLOSED)
            return WILL_ERR_CANCELLED;
        if (posting == POST_CLOSED - 1)
            return WILL_ERR_BUSY;
    } while (!atomic_compare_exchange_weak(&r->posting, &posting, posting + 1));
    action_t item = {fn, ctx};
    will_status_t status = WILL_ERR_INVALID;
    if (r->actions)
        status = xQueueSend(r->actions, &item, 0) == pdTRUE ? WILL_OK
                                                           : WILL_ERR_BUSY;
    if (status == WILL_OK)
        mark_ready(r, READY(SERVICE_ACTIONS));
    atomic_fetch_sub(&r->posting, 1);
    return status;
}

static will_status_t stop_workers(will_runtime_t *r) {
    if (atomic_load(&r->posting) != POST_CLOSED)
        return WILL_ERR_BUSY;
    action_t item;
    while (r->actions && xQueueReceive(r->actions, &item, 0) == pdTRUE)
        item.run(NULL, item.ctx);
    return WILL_OK;
}

will_status_t will_runtime_page_pull(void *ctx, const will_code_page_t *p,
                                     unsigned offset, void *out, unsigned n) {
    will_runtime_t *r = ctx;
    if (!r)
        return WILL_ERR_INVALID;
    if (r->stopping)
        return WILL_ERR_CANCELLED;
    return will_wcode_wcp_page_pull(r->code, p, offset, out, n);
}

will_status_t will_runtime_page_pull_whole(void *ctx,const will_code_page_t *p,
                                            void *out,unsigned n) {
    will_runtime_t *r=ctx;
    if(!r)return WILL_ERR_INVALID;
    if(r->stopping)return WILL_ERR_CANCELLED;
    return will_wcode_wcp_page_pull_whole(r->code,p,out,n);
}

will_status_t will_runtime_page_pull_whole_batched(void *ctx,const will_code_page_t *p,
                                                    void *out,unsigned n,unsigned batch) {
    will_runtime_t *r=ctx;
    if(!r)return WILL_ERR_INVALID;
    if(r->stopping)return WILL_ERR_CANCELLED;
    return will_wcode_wcp_page_pull_whole_batched(r->code,p,out,n,batch);
}

static will_status_t page_begin(void *ctx, const will_code_page_t *p,
                               unsigned offset, void *out, unsigned n) {
    will_runtime_t *r = ctx;
    if (!r) return WILL_ERR_INVALID;
    if (r->stopping) return WILL_ERR_CANCELLED;
    return will_wcode_wcp_page_begin(r->code, p, offset, out, n);
}

static will_status_t page_finish(void *ctx) {
    will_runtime_t *r = ctx;
    /* Closing cannot free the service until this accepted pull is drained. */
    return r ? will_wcode_wcp_page_finish(r->code) : WILL_ERR_INVALID;
}

const will_code_pull_async_t will_runtime_page_pull_async = {
    .begin = page_begin, .finish = page_finish,
};
#ifdef CONFIG_WILL_CODE_FAULT
typedef struct {
    SemaphoreHandle_t signal;
    bool idle;
} erase_gate_t;

static void sample_erase_gate(will_runtime_t *r, void *ctx) {
    erase_gate_t *gate = ctx;
    will_runtime_background_t sample;
    gate->idle = r && will_runtime_background_sample(r, &sample) &&
                 !uxQueueMessagesWaiting(r->actions) && !atomic_load(&r->dirty);
    xSemaphoreGive(gate->signal);
}

/* Called by the loader, never the network owner. A new owner snapshot is
 * required for each sector. Shutdown drains posted actions with NULL. */
will_status_t will_runtime_code_background_step(will_runtime_t *r, bool demand) {
    if (!r || xPortInIsrContext() || !xPortCanYield() ||
        xTaskGetCurrentTaskHandle() == r->owner) return WILL_ERR_INVALID;
    if (!demand) return will_wcode_background_step(false, false, true);
    StaticSemaphore_t storage;
    erase_gate_t gate = {.signal = xSemaphoreCreateBinaryStatic(&storage)};
    if (!gate.signal) return WILL_ERR_BUSY;
    will_status_t rc = will_runtime_post(r, sample_erase_gate, &gate);
    if (rc == WILL_OK) {
        while (xSemaphoreTake(gate.signal, portMAX_DELAY) != pdTRUE) {}
        rc = gate.idle ? will_wcode_background_step(true, true, false) : WILL_ERR_BUSY;
    }
    vSemaphoreDelete(gate.signal);
    return rc;
}
#endif
#endif

will_status_t will_runtime_close(will_runtime_t *runtime) {
    if (!runtime)
        return WILL_ERR_INVALID;
    runtime->stopping = true;
#ifdef ESP_PLATFORM
    atomic_fetch_or(&runtime->posting, POST_CLOSED);
#endif
    if (runtime->sync) {
        will_dsync_close(runtime->sync);
        runtime->sync = NULL;
    }
    will_status_t paging = will_wcode_wcp_stop(runtime->code);
#ifdef ESP_PLATFORM
    will_status_t workers = stop_workers(runtime);
    if (workers != WILL_OK)
        return workers;
#endif
#ifndef ESP_PLATFORM
    if (!host_actions(runtime, true))
        return WILL_ERR_BUSY;
#endif
    if (paging != WILL_OK)
        return paging;
    if (runtime->threads) {
        will_status_t status = will_dthread_service_destroy(runtime->threads);
        if (status != WILL_OK)
            return status;
        runtime->threads = NULL;
    }
    if (will_offload_close(runtime->offload) != WILL_OK)
        return WILL_ERR_BUSY;
    runtime->offload = NULL;
    if (runtime->scheduler) {
        will_status_t status = will_sched_destroy(runtime->scheduler);
        if (status != WILL_OK)
            return status;
        runtime->scheduler = NULL;
    }
#if defined(ESP_PLATFORM) && defined(CONFIG_WILL_CODE_FAULT)
    will_status_t code = will_wcode_stop(runtime);
    if (code != WILL_OK)
        return code;
#endif
    will_wcp_register(runtime->net, WILL_WCP_TASK_NOTIFY, NULL, NULL);
    will_wcp_rpc_destroy(runtime->rpc);
    will_wcode_wcp_destroy(runtime->code);
    will_wdsm_memory_destroy(runtime->memory);
    will_gaddr_destroy(runtime->addresses);
    will_txn_destroy(runtime->txn);
    will_wcp_destroy(runtime->net);
#ifdef ESP_PLATFORM
    if (runtime->actions)
        vQueueDelete(runtime->actions);
#else
    mtx_destroy(&runtime->queue_lock);
#endif
    free(runtime);
    return WILL_OK;
}

will_runtime_state_t will_runtime_state(const will_runtime_t *runtime) {
    if (!runtime || runtime->stopping)
        return WILL_RUNTIME_STOPPING;
    if (!runtime->net)
        return WILL_RUNTIME_LOCAL;
    return will_txn_view_ready(runtime->txn) ? WILL_RUNTIME_ACTIVE
                                             : WILL_RUNTIME_SYNCHRONIZING;
}
bool will_runtime_background_sample(const will_runtime_t *r,
                                     will_runtime_background_t *out) {
    if (!out) return false;
    *out = (will_runtime_background_t){0};
    if (!r || will_runtime_state(r) != WILL_RUNTIME_ACTIVE ||
        !will_wcp_pressure_sample(r->net, &out->link) || !out->link.running) {
        out->reasons = WILL_BACKGROUND_INACTIVE;
        return false;
    }
    if (out->link.control_queued || out->link.lane_depth[WILL_WCP_P0])
        out->reasons |= WILL_BACKGROUND_CONTROL;
    /* The existing queue has 24 tickets, 4 large payloads (one reserved for
     * P0) and 2 assemblies. Leave conservative room for foreground work. */
    if (out->link.tx_free < 4 || out->link.large_free < 2)
        out->reasons |= WILL_BACKGROUND_TX;
    if (!out->link.rx_free)
        out->reasons |= WILL_BACKGROUND_RX;
    if (will_txn_has_pending(r->txn) ||
        will_gaddr_deadline_ms(r->addresses) != UINT64_MAX)
        out->reasons |= WILL_BACKGROUND_TRANSACTION;
#ifdef ESP_PLATFORM
    out->heap_known = true;
    out->internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    out->largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (out->internal_free < 8192 || out->largest_internal < 1024)
        out->reasons |= WILL_BACKGROUND_MEMORY;
#endif
    return !out->reasons;
}

void will_runtime_owner_stats(const will_runtime_t *r, will_runtime_owner_stats_t *out) {
    if (out) *out = r ? r->owner_stats : (will_runtime_owner_stats_t){0};
}

will_sched_t *will_runtime_scheduler(const will_runtime_t *r) {
    return r && !r->stopping ? r->scheduler : NULL;
}
will_gaddr_space_t *will_runtime_addresses(const will_runtime_t *r) {
    return r && !r->stopping ? r->addresses : NULL;
}
will_wdsm_memory_t *will_runtime_memory(const will_runtime_t *r) {
    return r && !r->stopping ? r->memory : NULL;
}
const will_member_view_t *will_runtime_members(const will_runtime_t *r) {
    return r && !r->stopping ? will_txn_view(r->txn) : NULL;
}
will_wcp_t *will_runtime_transport(const will_runtime_t *r) {
    return r ? r->net : NULL;
}

will_txn_t *will_runtime_txn(const will_runtime_t *r) {
    return r && !r->stopping ? r->txn : NULL;
}

will_wcp_rpc_t *will_runtime_rpc(const will_runtime_t *r) {
    return r && !r->stopping ? r->rpc : NULL;
}

/* Compute only the services that can add a new ready bit. Already-ready
 * services will be polled regardless of their deadline. */
static uint64_t service_deadline(const will_runtime_t *r, enum service service) {
    switch (service) {
    case SERVICE_TXN: return will_txn_service_deadline_ms(r->txn);
    case SERVICE_ADDRESS: return will_gaddr_deadline_ms(r->addresses);
    case SERVICE_MEMORY: return will_wdsm_deadline_ms(r->memory);
    case SERVICE_RPC: return will_rpc_deadline_ms(r->rpc);
    case SERVICE_THREADS: {
        uint64_t a = will_dthread_deadline_ms(r->threads), b = will_offload_deadline(r->offload);
        uint64_t next = a < b ? a : b;
        uint64_t sync_due = r->sync ? will_dsync_deadline_ms(r->sync) : UINT64_MAX;
        return sync_due < next ? sync_due : next;
    }
    case SERVICE_CODE: return will_wcode_wcp_ready(r->code) ? 0 : UINT64_MAX;
    case SERVICE_ACTIONS:
#ifdef ESP_PLATFORM
        return r->actions && uxQueueMessagesWaiting(r->actions) ? 0 : UINT64_MAX;
#else
        return atomic_load(&r->queued) ? 0 : UINT64_MAX;
#endif
    case SERVICE_COUNT: break;
    }
    return UINT64_MAX;
}

static unsigned poll_txn(will_runtime_t *r, uint64_t now) {
    bool ready = will_txn_ready(r->txn);
    bool view_ready = will_txn_view_ready(r->txn);
    uint32_t version = will_txn_view(r->txn)->version;
    will_txn_state_t state = will_txn_state(r->txn);
    will_node_mask_t participants = will_txn_participants(r->txn);
    will_txn_poll(r->txn, now);
    if (ready == will_txn_ready(r->txn) && state == will_txn_state(r->txn) &&
        view_ready == will_txn_view_ready(r->txn) &&
        version == will_txn_view(r->txn)->version &&
        participants == will_txn_participants(r->txn))
        return 0;
    return READY(SERVICE_ADDRESS) | READY(SERVICE_MEMORY) | READY(SERVICE_THREADS);
}

static unsigned poll_service(will_runtime_t *r, enum service service, uint64_t now) {
    switch (service) {
    case SERVICE_TXN:
        return poll_txn(r, now);
    case SERVICE_ADDRESS: {
        will_txn_state_t before = will_txn_state(r->txn);
        will_gaddr_poll(r->addresses, now);
        if (before != will_txn_state(r->txn))
            return READY(SERVICE_TXN) | READY(SERVICE_MEMORY);
        break;
    }
    case SERVICE_MEMORY:
        will_wdsm_memory_poll(r->memory, now);
        if (will_txn_state(r->txn) == WILL_TXN_PREPARING)
            return READY(SERVICE_TXN);
        break;
    case SERVICE_RPC:
        will_wcp_rpc_poll(r->rpc, now);
        break;
    case SERVICE_THREADS:
        will_dthread_service_poll(r->threads, now);
        will_offload_poll(r->offload, now);
        if (r->sync) will_dsync_poll(r->sync);
        break;
    case SERVICE_CODE:
        will_wcode_wcp_poll(r->code);
        break;
    case SERVICE_ACTIONS:
#ifdef ESP_PLATFORM
        action_budget_t budget=begin_actions(r,r->control_budget);
        for (unsigned i = 0; r->actions && i < budget.limit; ++i) {
            action_t item;
            if (xQueueReceive(r->actions, &item, 0) != pdTRUE)
                break;
            item.run(r, item.ctx);
            ++r->owner_stats.action_runs;
            if (yield_actions(r,budget,i+1,uxQueueMessagesWaiting(r->actions)!=0)) break;
        }
#else
        host_actions(r, false);
#endif
        break;
    case SERVICE_COUNT:
        break;
    }
    return 0;
}

void will_runtime_update(will_runtime_t *r, uint64_t now) {
    if (!r || !r->net || r->stopping)
        return;
    if (r->owner_stats.calls && now >= r->owner_stats.last_update_ms) {
        uint64_t gap = now - r->owner_stats.last_update_ms;
        if (gap > r->owner_stats.max_gap_ms) r->owner_stats.max_gap_ms = gap;
    }
    ++r->owner_stats.calls;
    r->owner_stats.last_update_ms = now;
    unsigned ready = atomic_exchange(&r->dirty, 0);
    if (ready) ++r->owner_stats.explicit_dirty_updates;
    uint32_t progress = will_wcp_progress(r->net);
    if (progress != r->transport_progress) {
        r->transport_progress = progress;
        ready |= TRANSPORT_SERVICES;
        ++r->owner_stats.transport_dirty_updates;
    }
    /* An earlier owner wait snapshot is safe only with no intervening
     * transport progress or explicit worker signals. Consume it once. */
    bool reuse = !r->scan_all_deadlines && r->due_hint_valid && !ready &&
                 progress == r->due_hint_progress;
    r->due_hint_valid = false;
    if (reuse) ++r->owner_stats.deadline_cached_updates;
    for (unsigned i = 0; i < SERVICE_COUNT; ++i) {
        if (!r->scan_all_deadlines && (reuse || (ready & READY(i)))) {
            ++r->owner_stats.deadline_skips[i];
            if (reuse && r->due_hint[i] != UINT64_MAX && r->due_hint[i] <= now)
                ready |= READY(i);
            continue;
        }
        ++r->owner_stats.deadline_scans[i];
        uint64_t due = service_deadline(r, (enum service)i);
        if (due != UINT64_MAX && due <= now) ready |= READY(i);
    }
    if (!ready) ++r->owner_stats.idle_updates;

    /* Each service gets one turn. Earlier slots dirtied while polling carry
     * into the next update, along with concurrent worker signals. */
    for (unsigned offset = 0; offset < SERVICE_COUNT && ready; ++offset) {
        enum service service = (r->cursor + offset) % SERVICE_COUNT;
        unsigned bit = READY(service);
        if (ready & bit) {
            ready &= ~bit;
            ++r->owner_stats.service_polls[service];
            ready |= poll_service(r, service, now);
        }
    }
    r->cursor = (r->cursor + 1) % SERVICE_COUNT;
    if (ready)
        atomic_fetch_or(&r->dirty, ready);
}

will_wcp_status_t
will_runtime_thread(will_runtime_t *runtime, will_node_id_t peer,
                    will_epoch_t target, will_dthread_operation_t op,
                    will_request_id_t request, will_function_id_t entry,
                    will_version_t version, const void *args, size_t size,
                    uint32_t timeout, will_wcp_rpc_done_t done, void *ctx) {
    if (!peer_ready(runtime, peer))
        return WILL_WCP_OFFLINE;
    return will_dthread_call(runtime->rpc, peer, target, op, request, entry,
                             version, args, size, timeout, done, ctx);
}

will_wcp_status_t will_runtime_code(will_runtime_t *runtime,
                                    will_code_unit_id_t id, uint32_t block,
                                    uint32_t timeout, will_wcp_rpc_done_t done,
                                    void *ctx) {
    if (will_runtime_state(runtime) != WILL_RUNTIME_ACTIVE)
        return WILL_WCP_OFFLINE;
    return will_wcode_wcp_get(runtime->code, id, block, timeout, done, ctx);
}

unsigned will_runtime_page_pull_batch(void *ctx, const will_code_page_t *p) {
#ifdef ESP_PLATFORM
    will_runtime_t *r = ctx;
    return r && !r->stopping ? will_wcode_wcp_page_batch_blocking(r->code, p) : 0;
#else
    return p ? will_runtime_page_batch(ctx, p->unit.provider) : 0;
#endif
}
will_code_pull_plan_t will_runtime_page_plan(will_runtime_t *r,
    const will_code_page_t *p, bool enable) {
    return will_wcode_wcp_page_plan(r && !r->stopping ? r->code : NULL, p, enable);
}
will_code_pull_plan_t will_runtime_page_pull_plan(void *ctx,
    const will_code_page_t *p, bool enable) {
#ifdef ESP_PLATFORM
    will_runtime_t *r = ctx;
    return will_wcode_wcp_page_plan_blocking(r && !r->stopping ? r->code : NULL, p, enable);
#else
    return will_runtime_page_plan(ctx, p, enable);
#endif
}
unsigned will_runtime_page_batch(will_runtime_t *r, uint8_t peer) {
    return will_wcode_wcp_page_batch(r ? r->code : NULL, peer);
}

will_wcp_status_t will_runtime_page_request(will_runtime_t *r,
    const will_code_page_t *p, unsigned offset, unsigned length, uint32_t timeout,
    will_wcp_rpc_done_t done, void *ctx) {
    if (will_runtime_state(r) != WILL_RUNTIME_ACTIVE)
        return WILL_WCP_OFFLINE;
    return will_wcode_wcp_page_request(r->code, p, offset, length, timeout, done, ctx);
}

uint64_t will_runtime_deadline_ms(const will_runtime_t *r) {
    if (!r || !r->net || r->stopping)
        return UINT64_MAX;
    if (atomic_load(&r->dirty) || will_wcp_progress(r->net) != r->transport_progress)
        return 0;
    uint64_t next = UINT64_MAX;
    for (unsigned i = 0; i < SERVICE_COUNT; ++i) {
        uint64_t due = service_deadline(r, (enum service)i);
        if (due < next) next = due;
    }
    return next;
}

uint64_t will_runtime_prepare_wait(will_runtime_t *r) {
    if (!r || !r->net || r->stopping) return UINT64_MAX;
    ++r->owner_stats.prepare_wait_calls;
    r->due_hint_valid = false;
    uint32_t progress = will_wcp_progress(r->net);
    if (atomic_load(&r->dirty) || progress != r->transport_progress) return 0;
    uint64_t next = UINT64_MAX;
    for (unsigned i = 0; i < SERVICE_COUNT; ++i) {
        ++r->owner_stats.deadline_scans[i];
        uint64_t due=service_deadline(r, (enum service)i);
        r->due_hint[i]=due;
        if (due < next) next=due;
    }
    /* Recheck after scanning: producers publish dirty before notifying the
     * owner. A later signal still wakes the radio, invalidating on update. */
    if (atomic_load(&r->dirty) || will_wcp_progress(r->net)!=progress) return 0;
    r->due_hint_progress=progress;
    r->due_hint_valid=!r->scan_all_deadlines;
    return next;
}
