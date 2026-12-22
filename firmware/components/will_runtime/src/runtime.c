#include "willos/runtime/transport.h"
#include "willos/wcode/elf.h"
#include "willos/wcode/wcp_adapter.h"
#include <stdlib.h>
#include <string.h>

struct will_runtime {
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
    bool stopping;
};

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
    const will_member_view_t *view = will_txn_view(runtime->txn);
    will_wcp_node_status_t status;
    if (runtime->stopping || !will_txn_view_ready(runtime->txn) ||
        !will_wcp_node_status(runtime->net, peer, &status) || !status.online ||
        status.epoch != view->epoch[peer] || op != WILL_WCP_CODE_REQ ||
        object > UINT32_MAX || size != 4)
        return WILL_WCP_RPC_DENIED;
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
    if (will_runtime_state(runtime) != WILL_RUNTIME_ACTIVE ||
        !will_member_bit(msg->peer) ||
        !will_wcp_node_status(net, msg->peer, &node) || !node.online ||
        node.epoch != will_txn_view(runtime->txn)->epoch[msg->peer] ||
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

will_runtime_t *will_runtime_open(const will_runtime_config_t *config) {
    will_runtime_t *runtime = calloc(1, sizeof(*runtime));
    if (!runtime)
        return NULL;
    runtime->scheduler = will_sched_create();
    if (!runtime->scheduler)
        goto rollback;
    if (!config)
        return runtime;
    will_wcp_config_t net = config->network;
    if (!will_member_configure_mesh(&net, config->master, config->roster) ||
        !validate_images(config))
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
    const will_wcp_providers_t providers = {
        .code = fetch, .task = run_task, .ctx = runtime};
    runtime->rpc = will_wcp_rpc_create(runtime->net, &providers);
    if (!runtime->rpc || !will_wcp_register(runtime->net, WILL_WCP_TASK_NOTIFY,
                                            completed, runtime))
        goto rollback;
    return runtime;

rollback:
    will_runtime_close(runtime);
    return NULL;
}

will_status_t will_runtime_close(will_runtime_t *runtime) {
    if (!runtime)
        return WILL_ERR_INVALID;
    runtime->stopping = true;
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
    will_wcp_rpc_destroy(runtime->rpc);
    will_wdsm_memory_destroy(runtime->memory);
    will_gaddr_destroy(runtime->addresses);
    will_txn_destroy(runtime->txn);
    will_wcp_destroy(runtime->net);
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
    if (!runtime || runtime->stopping)
        return;
    will_txn_poll(runtime->txn, now);
    will_gaddr_poll(runtime->addresses, now);
    will_wdsm_memory_poll(runtime->memory, now);
    will_wcp_rpc_poll(runtime->rpc, now);
    will_dthread_service_poll(runtime->threads, now);
}

will_wcp_status_t
will_runtime_thread(will_runtime_t *runtime, will_node_id_t peer,
                    will_epoch_t target, will_dthread_operation_t op,
                    will_request_id_t request, will_function_id_t entry,
                    will_version_t version, const void *args, size_t size,
                    uint32_t timeout, will_wcp_rpc_done_t done, void *ctx) {
    if (will_runtime_state(runtime) != WILL_RUNTIME_ACTIVE)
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
    return will_wcode_wcp_fetch(runtime->rpc, unit->provider, id, unit->version,
                                block, timeout, done, ctx);
}
