#include "willos/runtime/transport.h"
#include "willos/wcode/elf.h"
#include "willos/wcode/wcp_adapter.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/wcode/fault.h"
#include <stdatomic.h>
typedef struct {
    will_runtime_action_t run;
    void *ctx;
} action_t;
enum { EMPTY, CLAIMED, QUEUED, WAITING, DONE, CLOSED };
typedef struct {
    atomic_uint phase;
    const will_code_page_t *page;
    void *dest;
    unsigned offset, length;
    will_status_t status;
    TaskHandle_t owner;
    StaticSemaphore_t storage;
    SemaphoreHandle_t signal;
} page_request_t;

enum { POST_CLOSED = 0x10000 };
#endif

enum { APPLY_SIZE = 37 };
typedef struct {
    uint64_t epoch, address;
    uint32_t generation, id;
    uint8_t key[APPLY_SIZE - 1];
    uint8_t reply[5];
} apply_record_t;

struct will_runtime {
    apply_record_t *apply;
    const will_apply_entry_t *methods;
    size_t apply_count;
#ifdef ESP_PLATFORM
    page_request_t request;
    QueueHandle_t actions;
    atomic_uint posting;
    atomic_bool stopping;
#else
    bool stopping;
#endif
    will_wcp_t *net;
    will_txn_t *txn;
    will_sched_t *scheduler;
    will_gaddr_space_t *addresses;
    will_wdsm_memory_t *memory;
    will_dthread_service_t *threads;
    will_wcp_rpc_t *rpc;
    const will_code_catalog_t *catalog;
    const will_runtime_code_t *code;
    size_t code_count;
    will_runtime_completion_t completed;
    void *completion_ctx;
    const will_code_manifest_t *pages;
    const will_runtime_code_t *images;
    size_t image_count;
};

static bool peer_current(const will_runtime_t *r, uint8_t peer,
                         const will_wcp_node_status_t *node) {
    if (r->stopping || !node->online || !will_txn_view_ready(r->txn))
        return false;
    const will_member_view_t *view = will_txn_view(r->txn);
    uint8_t local = will_wcp_local_id(r->net);
    return (view->roster & will_member_bit(local)) &&
           (view->roster & will_member_bit(peer)) &&
           view->epoch[local] == will_wcp_epoch(r->net) &&
           view->epoch[peer] == node->epoch;
}

static bool peer_ready(const will_runtime_t *r, uint8_t peer) {
    will_wcp_node_status_t node;
    return r && will_wcp_node_status(r->net, peer, &node) &&
           peer_current(r, peer, &node);
}

static will_wcp_rpc_result_t
apply_provider(void *ctx, will_wcp_type_t op, uint8_t peer, uint64_t address,
               uint32_t generation, const uint8_t *in, size_t size,
               uint8_t *out, size_t capacity, size_t *length) {
    will_runtime_t *r = ctx;
    will_wcp_node_status_t node;
    if (op != WILL_WCP_APPLY || size != APPLY_SIZE || !peer ||
        peer > WILL_WCP_MAX_NODES || !r->apply || in[0] > 1 || capacity < 5 ||
        !will_wcp_node_status(r->net, peer, &node) || !node.online ||
        will_wcp_read_le(in + 1, 8) != will_wcp_epoch(r->net))
        return WILL_WCP_RPC_DENIED;
    uint32_t id = will_wcp_read_le(in + 9, 4);
    apply_record_t *last = &r->apply[peer];
    if (!id)
        return WILL_WCP_RPC_DENIED;
    if (last->epoch == node.epoch && last->id == id) {
        if (last->address != address || last->generation != generation ||
            memcmp(last->key, in + 1, sizeof last->key))
            return WILL_WCP_RPC_DENIED;
        memcpy(out, last->reply, 5);
        *length = 5;
        return WILL_WCP_RPC_OK;
    }
    if (in[0] || (last->epoch == node.epoch && last->id > id))
        return WILL_WCP_RPC_MISSING;
    if (!peer_current(r, peer, &node))
        return WILL_WCP_RPC_DENIED;
    uint32_t ownership = will_wcp_read_le(in + 13, 4);
    uint32_t offset = will_wcp_read_le(in + 17, 4),
             n = will_wcp_read_le(in + 21, 4);
    uint32_t fn = will_wcp_read_le(in + 25, 4),
             ver = will_wcp_read_le(in + 29, 4);
    uint32_t arg = will_wcp_read_le(in + 33, 4), value = 0;
    will_mem_ref_t ref = {address, generation};
    will_page_id_t page;
    uint32_t delta;
    will_page_entry_t e;
    if (!n || n > 4096 || n > capacity ||
        !will_gaddr_locate(r->addresses, address, &page, &delta) || delta)
        return WILL_WCP_RPC_DENIED;
    const will_apply_entry_t *entry = NULL;
    for (size_t i = 0; i < r->apply_count; i++)
        if (r->methods[i].id == fn && r->methods[i].version == ver)
            entry = r->methods + i;
    if (!entry || !entry->run)
        return WILL_WCP_RPC_DENIED;
    will_status_t rc = will_gaddr_query(r->addresses, page, &e);
    if (!rc &&
        (e.generation != generation || e.ownership != ownership ||
         e.owner != will_wcp_local_id(r->net) || e.state != WILL_PAGE_OWNED))
        rc = WILL_ERR_STALE;
    if (!rc)
        rc = will_mem_read(r->memory, ref, offset, out, n);
    if (!rc && !entry->run(out, n, arg, &value))
        rc = WILL_ERR_REJECTED;
    if (!rc)
        rc = will_mem_write(r->memory, ref, offset, out, n);
    /* Scratch lives in the RPC response buffer. Only publish the result. */
    out[0] = rc == WILL_OK          ? 0
             : rc == WILL_ERR_BUSY  ? 1
             : rc == WILL_ERR_STALE ? 2
                                    : 3;
    will_wcp_write_le(out + 1, rc ? 0 : value, 4);
    *length = 5;
    *last = (apply_record_t){.epoch = node.epoch,
                             .address = address,
                             .generation = generation,
                             .id = id};
    memcpy(last->key, in + 1, sizeof last->key);
    memcpy(last->reply, out, 5);
    return WILL_WCP_RPC_OK;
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
        (!query && !peer_current(r, q->owner, &node)))
        return WILL_WCP_OFFLINE;
    uint8_t in[APPLY_SIZE] = {query};
    will_wcp_write_le(in + 1, q->owner_epoch, 8);
    will_wcp_write_le(in + 9, q->request, 4);
    will_wcp_write_le(in + 13, q->ownership, 4);
    will_wcp_write_le(in + 17, q->offset, 4);
    will_wcp_write_le(in + 21, q->length, 4);
    will_wcp_write_le(in + 25, q->function, 4);
    will_wcp_write_le(in + 29, q->version, 4);
    will_wcp_write_le(in + 33, q->argument, 4);
    return will_wcp_rpc_request(r->rpc, q->owner, WILL_WCP_APPLY,
                                q->ref.address, q->ref.generation, in,
                                sizeof in, timeout, done, ctx);
}

static will_wcp_rpc_result_t run_task(void *ctx, will_wcp_type_t op,
                                      uint8_t peer, uint64_t object,
                                      uint32_t version, const uint8_t *input,
                                      size_t size, uint8_t *out,
                                      size_t capacity, size_t *length) {
    will_runtime_t *runtime = ctx;
    if (runtime->stopping || !runtime->threads)
        return WILL_WCP_RPC_DENIED;
    return will_dthread_provider(runtime->threads, op, peer, object, version,
                                 input, size, out, capacity, length);
}

static will_wcp_rpc_result_t fetch(void *ctx, will_wcp_type_t op, uint8_t peer,
                                   uint64_t object, uint32_t version,
                                   const uint8_t *input, size_t size,
                                   uint8_t *out, size_t capacity,
                                   size_t *length) {
    will_runtime_t *runtime = ctx;
    if (!peer_ready(runtime, peer) || op != WILL_WCP_CODE_REQ ||
        object > UINT32_MAX || (size != 4 && size != 48))
        return WILL_WCP_RPC_DENIED;
    if (size == 48) {
        uint32_t base = will_wcp_read_le(input, 4),
                 start = will_wcp_read_le(input + 4, 4);
        unsigned amount = will_wcp_read_le(input + 8, 4);
        const will_code_page_t *p = will_wcode_lookup(runtime->pages, base);
        if (!p || base != p->unit.logical_address || object != p->unit.id ||
            version != p->unit.version ||
            p->unit.abi != will_wcp_read_le(input + 12, 4) ||
            memcmp(input + 16, p->unit.sha256, 32) || !amount ||
            amount > capacity || start >= p->unit.byte_size ||
            amount > p->unit.byte_size - start)
            return WILL_WCP_RPC_DENIED;
        for (size_t i = 0; i < runtime->image_count; i++) {
            const will_runtime_code_t *im = runtime->images + i;
            if (im->id == object && im->size == p->unit.byte_size &&
                im->bytes) {
                memcpy(out, im->bytes + start, amount);
                *length = amount;
                return WILL_WCP_RPC_OK;
            }
        }
        return WILL_WCP_RPC_MISSING;
    }
    const will_code_unit_t *unit = will_wcode_unit(runtime->catalog, object);
    if (!unit || unit->version != version)
        return WILL_WCP_RPC_MISSING;
    const uint64_t offset =
        will_wcp_read_le(input, 4) * WILL_RUNTIME_CODE_BLOCK;
    for (size_t i = 0; i < runtime->code_count; ++i) {
        const will_runtime_code_t *image = &runtime->code[i];
        if (image->id != unit->id)
            continue;
        if (offset >= image->size)
            return WILL_WCP_RPC_MISSING;
        size_t amount = image->size - (size_t)offset;
        if (amount > WILL_RUNTIME_CODE_BLOCK)
            amount = WILL_RUNTIME_CODE_BLOCK;
        if (amount > capacity)
            return WILL_WCP_RPC_DENIED;
        memcpy(out, image->bytes + (size_t)offset, amount);
        *length = amount;
        return WILL_WCP_RPC_OK;
    }
    return WILL_WCP_RPC_MISSING;
}

static bool completed(will_wcp_t *net, const will_wcp_message_t *msg,
                      void *ctx) {
    will_runtime_t *runtime = ctx;
    will_wcp_node_status_t node;
    will_local_thread_t thread;
    will_local_state_t state;
    uint32_t result;
    if (!will_wcp_node_status(net, msg->peer, &node) ||
        !peer_current(runtime, msg->peer, &node) ||
        !will_dthread_decode_completion(msg, &thread, &state, &result))
        return false;
    if (runtime->completed)
        runtime->completed(runtime->completion_ctx, msg->peer, node.epoch,
                           msg->transaction, thread, state, result);
    return true;
}

static bool validate_images(const will_runtime_config_t *config) {
    if ((!config->catalog && (config->entry_count || config->code_count)) ||
        (config->code_count && !config->code) ||
        (config->catalog &&
         will_wcode_catalog_validate(config->catalog) != WILL_OK) ||
        config->code_count > WILL_WCODE_MAX_UNITS)
        return false;
    for (size_t i = 0; i < config->code_count; ++i) {
        const will_runtime_code_t *image = &config->code[i];
        const will_code_unit_t *unit =
            will_wcode_unit(config->catalog, image->id);
        if (!unit || unit->provider != config->network.local_id ||
            (i && config->code[i - 1].id >= image->id) ||
            !will_wcode_matches_digest(unit, image->bytes, image->size))
            return false;
    }
    return true;
}

static bool validate_page_images(const will_runtime_config_t *config) {
    const will_code_manifest_t *manifest = config->pages;
    if (!manifest)
        return !config->image_count;
    if (will_wcode_manifest_validate(manifest) != WILL_OK ||
        config->image_count > manifest->count ||
        (config->image_count && !config->images))
        return false;
    uint32_t registered = 0;
    for (size_t i = 0; i < config->image_count; ++i) {
        const will_runtime_code_t *image = config->images + i;
        unsigned slot = 0;
        while (slot < manifest->count &&
               manifest->pages[slot].unit.id != image->id)
            ++slot;
        if (slot == manifest->count)
            return false;
        const will_code_page_t *page = manifest->pages + slot;
        uint32_t bit = UINT32_C(1) << slot;
        if ((registered & bit) ||
            page->unit.provider != config->network.local_id ||
            !will_wcode_page_matches_digest(page, image->bytes, image->size))
            return false;
        registered |= bit;
    }
    return true;
}

will_runtime_t *will_runtime_open(const will_runtime_config_t *config) {
    will_runtime_t *runtime = calloc(1, sizeof(*runtime));
    if (!runtime)
        return NULL;
#ifdef ESP_PLATFORM
    atomic_init(&runtime->stopping, false);
    atomic_init(&runtime->posting, 0);
    atomic_init(&runtime->request.phase, EMPTY);
    if (config) {
        runtime->actions=xQueueCreate(8,sizeof(action_t));
        if(!runtime->actions){free(runtime);return NULL;}
    }
    runtime->request.owner = xTaskGetCurrentTaskHandle();
    runtime->request.signal =
        xSemaphoreCreateBinaryStatic(&runtime->request.storage);
#endif
    runtime->scheduler = will_sched_create();
    if (!runtime->scheduler)
        goto rollback;
    if (!config)
        return runtime;
    will_wcp_config_t net = config->network;
    if (!will_member_configure_mesh(&net, config->master, config->roster) ||
        !validate_images(config) || !validate_page_images(config))
        goto rollback;
    runtime->net = will_wcp_create(&net);
    if (!runtime->net || will_wcp_start(runtime->net) != WILL_WCP_OK)
        goto rollback;
    const will_txn_config_t txn_config = {.master = config->master,
                                          .roster = config->roster};
    runtime->txn = config->open_transactions
                       ? config->open_transactions(runtime->net, config->master,
                                                   config->roster)
                       : will_txn_create(runtime->net, &txn_config);
    if (!runtime->txn)
        goto rollback;
    runtime->addresses = will_gaddr_create(runtime->net, runtime->txn,
                                           config->base, config->page_size);
    if (!runtime->addresses)
        goto rollback;
    runtime->memory =
        will_wdsm_memory_create(runtime->net, runtime->txn, runtime->addresses);
    if (!runtime->memory ||
        (config->fixed_window && !will_mem_enable_window(runtime->memory)))
        goto rollback;
    runtime->pages = config->pages;
    runtime->images = config->images;
    runtime->image_count = config->image_count;
    runtime->catalog = config->catalog;
    runtime->code = config->code;
    runtime->code_count = config->code_count;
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
    if (config->method_count) {
        if (!config->methods || config->method_count > 64)
            goto rollback;
        for (size_t i = 0; i < config->method_count; i++) {
            const will_apply_entry_t *m = config->methods + i;
            if (!m->run || !m->id || !m->version)
                goto rollback;
            for (size_t j = 0; j < i; j++)
                if (config->methods[j].id == m->id &&
                    config->methods[j].version == m->version)
                    goto rollback;
        }
        runtime->methods = config->methods;
        runtime->apply_count = config->method_count;
        runtime->apply =
            calloc(WILL_WCP_MAX_NODES + 1, sizeof(*runtime->apply));
        if (!runtime->apply)
            goto rollback;
    }
    const will_wcp_providers_t providers = {.apply = apply_provider,
                                            .code = fetch,
                                            .task = run_task,
                                            .ctx = runtime};
    runtime->rpc = will_wcp_rpc_create(runtime->net, &providers);
    if (!runtime->rpc || !will_wcp_register(runtime->net, WILL_WCP_TASK_NOTIFY,
                                            completed, runtime))
        goto rollback;
    return runtime;

rollback:
    will_runtime_close(runtime);
    return NULL;
}

#ifdef ESP_PLATFORM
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
        will_wcp_espnow_wake();
    atomic_fetch_sub(&r->posting, 1);
    return status;
}

static void page_done(page_request_t *q, will_status_t status) {
    q->status = status;
    q->dest = NULL;
    q->phase = DONE;
    xSemaphoreGive(q->signal);
}

static void page_reply(will_wcp_rpc_result_t rc, const uint8_t *data,
                       size_t len, void *ctx) {
    will_runtime_t *r = ctx;
    page_request_t *q = &r->request;
    if (r->stopping) {
        page_done(q, WILL_ERR_CANCELLED);
        return;
    }
    will_status_t status =
        rc == WILL_WCP_RPC_TIMEOUT ? WILL_ERR_TIMEOUT : WILL_ERR_REJECTED;
    if (rc == WILL_WCP_RPC_OK && len == q->length) {
        memcpy(q->dest, data, len);
        status = WILL_OK;
    }
    page_done(q, status);
}

static will_status_t stop_workers(will_runtime_t *r) {
    page_request_t *q = &r->request;
    unsigned phase = atomic_load(&q->phase);
    /* RPC cancellation detaches the request and invokes page_reply. */
    if (phase == QUEUED ||
        (phase == WAITING && !will_wcp_rpc_cancel(r->rpc, page_reply, r)))
        page_done(q, WILL_ERR_CANCELLED);
    unsigned idle = EMPTY;
    bool sealed = atomic_compare_exchange_strong(&q->phase, &idle, CLOSED) ||
                  idle == CLOSED;
    if (atomic_load(&r->posting) != POST_CLOSED)
        return WILL_ERR_BUSY;
    action_t item;
    while (r->actions && xQueueReceive(r->actions, &item, 0) == pdTRUE)
        item.run(NULL, item.ctx);
    return sealed ? WILL_OK : WILL_ERR_BUSY;
}
static void pump_page(will_runtime_t *r) {
    page_request_t *q = &r->request;
    if (q->phase != QUEUED)
        return;
    q->phase = WAITING;
    will_wcp_status_t rc = will_runtime_page_request(
        r, q->page, q->offset, q->length, 3000, page_reply, r);
    if (rc != WILL_WCP_OK)
        page_done(q, rc == WILL_WCP_BUSY ? WILL_ERR_BUSY : WILL_ERR_OFFLINE);
}
will_status_t will_runtime_page_pull(void *ctx, const will_code_page_t *p,
                                     unsigned offset, void *out, unsigned n) {
    will_runtime_t *r = ctx;
    if (!r || !p || !out || offset >= p->unit.byte_size || !n ||
        n > p->unit.byte_size - offset || xPortInIsrContext() ||
        xTaskGetCurrentTaskHandle() == r->request.owner)
        return WILL_ERR_INVALID;
    if (r->stopping)
        return WILL_ERR_CANCELLED;
    page_request_t *q = &r->request;
    unsigned idle = EMPTY;
    if (!atomic_compare_exchange_strong(&q->phase, &idle, CLAIMED))
        return idle == CLOSED ? WILL_ERR_CANCELLED : WILL_ERR_BUSY;
    if (r->stopping) {
        q->phase = EMPTY;
        return WILL_ERR_CANCELLED;
    }
    for (size_t i = 0; i < r->image_count; i++) {
        const will_runtime_code_t *im = r->images + i;
        if (im->id == p->unit.id && im->bytes &&
            im->size == p->unit.byte_size) {
            memcpy(out, im->bytes + offset, n);
            q->phase = EMPTY;
            return WILL_OK;
        }
    }
    q->page = p;
    q->dest = out;
    q->offset = offset;
    q->length = n;
    q->phase = QUEUED;
    will_wcp_espnow_wake();
    while (xSemaphoreTake(q->signal, portMAX_DELAY) != pdTRUE) {
    }
    will_status_t result = q->status;
    q->phase = EMPTY;
    return result;
}
#endif
will_status_t will_runtime_close(will_runtime_t *runtime) {
    if (!runtime)
        return WILL_ERR_INVALID;
    runtime->stopping = true;
#ifdef ESP_PLATFORM
    atomic_fetch_or(&runtime->posting, POST_CLOSED);
    will_status_t workers = stop_workers(runtime);
    if (workers != WILL_OK)
        return workers;
#endif
    if (runtime->threads) {
        will_status_t status = will_dthread_service_destroy(runtime->threads);
        if (status != WILL_OK)
            return status;
        runtime->threads = NULL;
    }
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
    will_wcp_rpc_destroy(runtime->rpc);
    will_wdsm_memory_destroy(runtime->memory);
    will_gaddr_destroy(runtime->addresses);
    will_txn_destroy(runtime->txn);
    will_wcp_destroy(runtime->net);
#ifdef ESP_PLATFORM
    if (runtime->actions)
        vQueueDelete(runtime->actions);
    vSemaphoreDelete(runtime->request.signal);
#endif
    free(runtime->apply);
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

void will_runtime_update(will_runtime_t *runtime, uint64_t now) {
    if (!runtime)
        return;
    if (runtime->stopping)
        return;
    will_txn_poll(runtime->txn, now);
    will_gaddr_poll(runtime->addresses, now);
    will_wdsm_memory_poll(runtime->memory, now);
    will_wcp_rpc_poll(runtime->rpc, now);
#ifdef ESP_PLATFORM
    pump_page(runtime);
    action_t item;
    for (unsigned i=0; runtime->actions && i<8 &&
         xQueueReceive(runtime->actions,&item,0)==pdTRUE; i++)
        item.run(runtime,item.ctx);
#endif
    will_dthread_service_poll(runtime->threads, now);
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
    const will_code_unit_t *unit = will_wcode_unit(runtime->catalog, id);
    if (!unit)
        return WILL_WCP_NOT_FOUND;
    if ((uint64_t)block * WILL_RUNTIME_CODE_BLOCK >= unit->byte_size)
        return WILL_WCP_INVALID;
    if (!peer_ready(runtime, unit->provider))
        return WILL_WCP_OFFLINE;
    return will_wcode_wcp_fetch(runtime->rpc, unit->provider, id, unit->version,
                                block, timeout, done, ctx);
}

unsigned will_runtime_page_batch(will_runtime_t *r, uint8_t peer) {
    will_wcp_peer_limits_t l;
    if (!r || !will_wcp_peer_limits(r->net, peer, &l) || l.max_message <= 5)
        return 0;
    unsigned n = l.max_message - 5;
    if (l.frame_limit <= 250 && n > 4096)
        n = 4096;
    return n & ~3u;
}
will_wcp_status_t
will_runtime_page_request(will_runtime_t *r, const will_code_page_t *p,
                          unsigned offset, unsigned length, uint32_t timeout,
                          will_wcp_rpc_done_t done, void *ctx) {
    if (will_runtime_state(r) != WILL_RUNTIME_ACTIVE)
        return WILL_WCP_OFFLINE;
    if (!p || !length || offset >= p->unit.byte_size ||
        length > p->unit.byte_size - offset ||
        length > will_runtime_page_batch(r, p->unit.provider))
        return WILL_WCP_INVALID;
    if (!peer_ready(r, p->unit.provider))
        return WILL_WCP_OFFLINE;
    uint8_t body[48];
    will_wcp_write_le(body, p->unit.logical_address, 4);
    will_wcp_write_le(body + 4, offset, 4);
    will_wcp_write_le(body + 8, length, 4);
    will_wcp_write_le(body + 12, p->unit.abi, 4);
    memcpy(body + 16, p->unit.sha256, 32);
    return will_wcp_rpc_request(r->rpc, p->unit.provider, WILL_WCP_CODE_REQ,
                                p->unit.id, p->unit.version, body, sizeof body,
                                timeout, done, ctx);
}

uint64_t will_runtime_deadline_ms(const will_runtime_t *s) {
    if(!s || !s->net || s->stopping) return 0;
    if(!will_txn_ready(s->txn)) {
        const will_member_view_t *v=will_txn_view(s->txn);
        if(v->reachable==v->roster || will_txn_state(s->txn)==WILL_TXN_PREPARING ||
           (v->master!=will_wcp_local_id(s->net) &&
            (v->reachable & will_member_bit(v->master)))) return 0;
    }
    uint64_t due=will_rpc_deadline_ms(s->rpc);
    uint64_t other=will_gaddr_deadline_ms(s->addresses);
    if(other<due) due=other;
    other=will_wdsm_deadline_ms(s->memory);
    if(other<due) due=other;
    other=will_dthread_deadline_ms(s->threads);
    return other<due ? other : due;
}
