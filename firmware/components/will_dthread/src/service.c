#include "willos/dthread/service.h"
#include "willos/common/endian.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#endif
#include <stdlib.h>
#include <string.h>

enum { REQUEST_BYTES = 14, REPLY_BYTES = 32, WIRE_VERSION = 1 };

typedef struct {
    will_node_id_t client;
    will_epoch_t epoch;
    will_request_id_t request;
    will_local_thread_t thread;
    const will_dthread_entry_t *entry;
    uint8_t args[WILL_DTHREAD_ARGS_MAX];
    size_t size;
    bool notified;
    will_status_t execution;
} job_t;

typedef struct {
    will_epoch_t epoch;
    will_request_id_t last, reaped;
    will_dthread_reply_t result;
} client_t;

struct will_dthread_service {
    will_wcp_t *net;
    will_txn_t *txn;
    will_sched_t *scheduler;
    const will_dthread_entry_t *entries;
    size_t count;
    uint32_t storage_free;
    unsigned priority;
    bool closing;
    uint64_t next_poll;
    uint32_t completion_epoch;
    client_t clients[WILL_WCP_MAX_NODES + 1];
    job_t jobs[WILL_SCHED_MAX_TASKS];
};

static const will_status_t codes[] = {
    WILL_OK,
    WILL_ERR_INVALID,
    WILL_ERR_BUSY,
    WILL_ERR_OFFLINE,
    WILL_ERR_REJECTED,
    WILL_ERR_STALE,
    WILL_ERR_NOT_FOUND,
    WILL_ERR_NO_SPACE,
    WILL_ERR_TIMEOUT,
    WILL_ERR_CANCELLED,
    WILL_ERR_IO,
    WILL_ERR_UNSUPPORTED,
};

will_dthread_service_t *will_dthread_service_create(
    will_wcp_t *net, will_txn_t *txn, will_sched_t *scheduler,
    const will_code_catalog_t *catalog, const will_dthread_entry_t *entries,
    size_t count, uint32_t storage, unsigned priority) {
    if (!net || !txn || !scheduler || !entries || !count ||
        will_wcode_catalog_validate(catalog) != WILL_OK ||
        count > catalog->function_count)
        return NULL;
    for (size_t i = 0; i < count; ++i) {
        const will_dthread_entry_t *entry = &entries[i];
        const will_code_function_t *function =
            will_wcode_function(catalog, entry->id);
        const will_code_unit_t *unit =
            function ? will_wcode_unit(catalog, function->unit) : NULL;
        bool executable = entry->execute != NULL;
#ifdef CONFIG_WILL_CODE_FAULT
        if (!executable)
            executable = entry->resources.stack_bytes >= 16384;
#endif
        if (!unit || !executable || unit->version != entry->version ||
            entry->resources.stack_bytes < WILL_SCHED_MIN_STACK ||
            entry->resources.max_load_permille > 1000 ||
            (i && entries[i - 1].id >= entry->id))
            return NULL;
    }
    will_dthread_service_t *service = calloc(1, sizeof(*service));
    if (service) {
        service->net = net;
        service->txn = txn;
        service->scheduler = scheduler;
        service->entries = entries;
        service->count = count;
        service->storage_free = storage;
        service->priority = priority;
    }
    return service;
}

static void retire(will_dthread_service_t *service, job_t *job) {
    if (will_sched_reap(service->scheduler, job->thread) == WILL_OK)
        *job = (job_t){0};
    else
        will_sched_cancel(service->scheduler, job->thread);
}

enum { COMPLETION_BYTES = 10, COMPLETION_INTERVAL_MS = 10 };

bool will_dthread_decode_completion(const will_wcp_message_t *msg,
                                    will_local_thread_t *thread,
                                    will_local_state_t *state,
                                    uint32_t *result) {
    if (!msg || !thread || !state || !result || !msg->data ||
        msg->type != WILL_WCP_TASK_NOTIFY || msg->length != COMPLETION_BYTES ||
        !msg->transaction || msg->data[0] != WIRE_VERSION ||
        (msg->data[1] != WILL_THREAD_COMPLETE &&
         msg->data[1] != WILL_THREAD_CANCELLED))
        return false;
    const will_local_thread_t id = will_read_le(msg->data + 2, 4);
    if (!id)
        return false;
    *thread = id;
    *state = msg->data[1];
    *result = will_read_le(msg->data + 6, 4);
    return true;
}

static void notify_completion(will_dthread_service_t *service, job_t *job) {
    will_local_state_t state;
    uint32_t result = 0;
    if (job->notified ||
        will_sched_query(service->scheduler, job->thread, &state, &result) !=
            WILL_OK ||
        (state != WILL_THREAD_COMPLETE && state != WILL_THREAD_CANCELLED))
        return;
    if (state == WILL_THREAD_COMPLETE && job->execution != WILL_OK) {
        state = WILL_THREAD_CANCELLED;
        result = job->execution;
    }
    const will_wcp_options_t options = {WILL_WCP_P1, true, job->request};
    uint8_t data[COMPLETION_BYTES] = {WIRE_VERSION, state};
    will_write_le(data + 2, job->thread, 4);
    will_write_le(data + 6, result, 4);
    job->notified =
        will_wcp_send(service->net, job->client, WILL_WCP_TASK_NOTIFY, data,
                      sizeof(data), &options, NULL, NULL, NULL) == WILL_WCP_OK;
}

void will_dthread_service_poll(will_dthread_service_t *service, uint64_t now) {
    if (!service) return;
    uint32_t completion = will_sched_completion_epoch(service->scheduler);
    if (!service->closing && now < service->next_poll &&
        completion == service->completion_epoch) return;
    service->completion_epoch = completion;
    service->next_poll = now + COMPLETION_INTERVAL_MS;
    const will_member_view_t *view = will_txn_view(service->txn);
    const bool ready = !service->closing && will_txn_view_ready(service->txn);
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        job_t *job = &service->jobs[i];
        if (!job->thread)
            continue;
        if (service->closing || (view->epoch[job->client] &&
                                 view->epoch[job->client] != job->epoch))
            retire(service, job);
        else if (ready)
            notify_completion(service, job);
    }
}

will_status_t will_dthread_service_destroy(will_dthread_service_t *service) {
    if (!service)
        return WILL_ERR_INVALID;
    service->closing = true;
    will_dthread_service_poll(service, 0);
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i)
        if (service->jobs[i].thread)
            return WILL_ERR_BUSY;
    free(service);
    return WILL_OK;
}

static uint32_t run(will_sched_control_t *control, void *ctx) {
    job_t *job = ctx;
#ifdef CONFIG_WILL_CODE_FAULT
    if (!job->entry->execute) {
        uint32_t value = 0;
        job->execution = will_wcode_run(
            job->entry->id, job->entry->version, (uintptr_t)control,
            (uintptr_t)job->args, job->size, &value);
        return value;
    }
#endif
    return job->entry->execute(control, job->args, job->size);
}

static job_t *lookup(will_dthread_service_t *service, will_node_id_t client,
                     will_epoch_t epoch, will_request_id_t request) {
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        job_t *job = &service->jobs[i];
        if (job->thread && job->client == client && job->epoch == epoch &&
            job->request == request)
            return job;
    }
    return NULL;
}

static will_status_t create_job(will_dthread_service_t *service,
                                will_node_id_t peer, will_epoch_t epoch,
                                will_request_id_t request,
                                will_function_id_t function,
                                will_version_t version, const uint8_t *args,
                                size_t size, job_t **out) {
    job_t *job = lookup(service, peer, epoch, request);
    if (job) {
        if (job->entry->id != function || job->entry->version != version ||
            job->size != size || memcmp(job->args, args, size))
            return WILL_ERR_REJECTED;
        *out = job;
        return WILL_OK;
    }
    client_t *client = &service->clients[peer];
    if (client->epoch == epoch && client->last >= request)
        return WILL_ERR_STALE;
    const will_dthread_entry_t *entry = NULL;
    for (size_t i = 0; i < service->count; ++i)
        if (service->entries[i].id == function &&
            service->entries[i].version == version) {
            entry = &service->entries[i];
            break;
        }
    if (!entry)
        return WILL_ERR_NOT_FOUND;
#ifdef CONFIG_WILL_CODE_FAULT
    if (!entry->execute && !will_wcode_faultable())
        return WILL_ERR_BUSY;
#endif
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        job = &service->jobs[i];
        if (job->thread)
            continue;
        *job = (job_t){.client = peer,
                       .epoch = epoch,
                       .request = request,
                       .entry = entry,
                       .size = size};
        memcpy(job->args, args, size);
        will_status_t status = will_sched_spawn(
            service->scheduler, &entry->resources, service->storage_free,
            service->priority, run, job, &job->thread);
        if (status != WILL_OK) {
            *job = (job_t){0};
            return status;
        }
        if (client->epoch != epoch)
            *client = (client_t){.epoch = epoch};
        client->last = request;
        *out = job;
        return WILL_OK;
    }
    return WILL_ERR_NO_SPACE;
}

static void encode(uint8_t *bytes, const will_dthread_reply_t *reply) {
    memset(bytes, 0, REPLY_BYTES);
    bytes[0] = WIRE_VERSION;
    bytes[1] = 1;
    for (uint8_t code = 0; code < sizeof(codes) / sizeof(codes[0]); ++code)
        if (codes[code] == reply->status)
            bytes[1] = code;
    bytes[2] = reply->state;
    bytes[3] = reply->resources.load_valid;
    will_write_le(bytes + 4, reply->thread, 4);
    will_write_le(bytes + 8, reply->result, 4);
    will_write_le(bytes + 12, reply->resources.free_ram, 4);
    will_write_le(bytes + 16, reply->resources.largest_stack, 4);
    will_write_le(bytes + 20, reply->resources.storage_free, 4);
    will_write_le(bytes + 24, reply->resources.system_tasks, 4);
    will_write_le(bytes + 28, reply->resources.load_permille, 2);
    bytes[30] = reply->resources.free_slots;
}

bool will_dthread_decode(const uint8_t *bytes, size_t size, uint64_t observed,
                         will_dthread_reply_t *reply) {
    if (!reply || !bytes || size != REPLY_BYTES || bytes[0] != WIRE_VERSION ||
        bytes[1] >= sizeof(codes) / sizeof(codes[0]) ||
        bytes[2] > WILL_THREAD_CANCELLED || bytes[3] > 1 ||
        bytes[30] > WILL_SCHED_MAX_TASKS || bytes[31] ||
        will_read_le(bytes + 28, 2) > 1000)
        return false;
    *reply = (will_dthread_reply_t){
        .status = codes[bytes[1]],
        .state = bytes[2],
        .thread = will_read_le(bytes + 4, 4),
        .result = will_read_le(bytes + 8, 4),
        .resources =
            {
                .observed_ms = observed,
                .load_valid = bytes[3],
                .free_ram = will_read_le(bytes + 12, 4),
                .largest_stack = will_read_le(bytes + 16, 4),
                .storage_free = will_read_le(bytes + 20, 4),
                .system_tasks = will_read_le(bytes + 24, 4),
                .load_permille = will_read_le(bytes + 28, 2),
                .free_slots = bytes[30],
            },
    };
    return true;
}

will_wcp_rpc_result_t will_dthread_provider(void *ctx, will_wcp_type_t type,
                                            uint8_t peer, uint64_t object,
                                            uint32_t version,
                                            const uint8_t *input, size_t size,
                                            uint8_t *out, size_t capacity,
                                            size_t *length) {
    will_dthread_service_t *service = ctx;
    if (!service || service->closing || type != WILL_WCP_TASK_CREATE ||
        !will_member_bit(peer) || !input || !out || !length ||
        size < REQUEST_BYTES || size > REQUEST_BYTES + WILL_DTHREAD_ARGS_MAX ||
        input[0] != WIRE_VERSION || input[1] < WILL_DTHREAD_RESOURCES ||
        input[1] > WILL_DTHREAD_REAP || capacity < REPLY_BYTES)
        return WILL_WCP_RPC_DENIED;
    const will_dthread_operation_t op = input[1];
    const will_request_id_t request = will_read_le(input + 2, 4);
    const will_epoch_t target = will_read_le(input + 6, 8);
    if ((op == WILL_DTHREAD_RESOURCES ? request != 0 : !request) ||
        (op == WILL_DTHREAD_CREATE
             ? !object || object > UINT32_MAX || !version
             : object || version || size != REQUEST_BYTES))
        return WILL_WCP_RPC_DENIED;
    will_dthread_reply_t reply = {0};
    will_wcp_node_status_t node;
    const will_member_view_t *view = will_txn_view(service->txn);
    if (!will_txn_view_ready(service->txn) ||
        !(will_txn_participants(service->txn) & will_member_bit(peer)) ||
        !will_wcp_node_status(service->net, peer, &node) || !node.online ||
        node.epoch != view->epoch[peer])
        reply.status = WILL_ERR_OFFLINE;
    else if (target != will_wcp_epoch(service->net))
        reply.status = WILL_ERR_STALE;
    else if (op == WILL_DTHREAD_RESOURCES)
        reply.status = will_sched_sample(
            service->scheduler, service->storage_free, &reply.resources);
    else {
        job_t *job = NULL;
        client_t *client = &service->clients[peer];
        if (op == WILL_DTHREAD_CREATE) {
            reply.status =
                create_job(service, peer, node.epoch, request, object, version,
                           input + REQUEST_BYTES, size - REQUEST_BYTES, &job);
        } else {
            job = lookup(service, peer, node.epoch, request);
            if (!job && op == WILL_DTHREAD_REAP &&
                client->epoch == node.epoch && client->reaped == request)
                reply = client->result;
            else if (!job)
                reply.status = WILL_ERR_NOT_FOUND;
        }
        if (job && reply.status == WILL_OK) {
            reply.thread = job->thread;
            reply.status = will_sched_query(service->scheduler, job->thread,
                                            &reply.state, &reply.result);
            if (reply.status == WILL_OK &&
                reply.state == WILL_THREAD_COMPLETE &&
                job->execution != WILL_OK) {
                reply.state = WILL_THREAD_CANCELLED;
                reply.result = job->execution;
                if (op != WILL_DTHREAD_REAP)
                    reply.status = job->execution;
            }
            if (reply.status == WILL_OK && op == WILL_DTHREAD_CANCEL)
                reply.status =
                    will_sched_cancel(service->scheduler, job->thread);
            if (reply.status == WILL_OK && op == WILL_DTHREAD_REAP) {
                /* Only reap a terminal snapshot. A running worker can finish
                 * between query and reap, losing its result permanently. */
                if (reply.state == WILL_THREAD_COMPLETE ||
                    reply.state == WILL_THREAD_CANCELLED)
                    reply.status =
                        will_sched_reap(service->scheduler, job->thread);
                else
                    reply.status = WILL_ERR_BUSY;
                if (reply.status == WILL_OK) {
                    client->reaped = request;
                    client->result = reply;
                    *job = (job_t){0};
                }
            }
        }
    }
    encode(out, &reply);
    *length = REPLY_BYTES;
    return WILL_WCP_RPC_OK;
}

will_wcp_status_t
will_dthread_call(will_wcp_rpc_t *rpc, will_node_id_t peer, will_epoch_t target,
                  will_dthread_operation_t op, will_request_id_t request,
                  will_function_id_t entry, will_version_t version,
                  const void *args, size_t size, uint32_t timeout,
                  will_wcp_rpc_done_t done, void *ctx) {
    if (!target || op < WILL_DTHREAD_RESOURCES || op > WILL_DTHREAD_REAP ||
        size > WILL_DTHREAD_ARGS_MAX || (size && !args) ||
        (op == WILL_DTHREAD_RESOURCES ? request != 0 : !request) ||
        (op == WILL_DTHREAD_CREATE ? !entry || !version
                                   : entry || version || size))
        return WILL_WCP_INVALID;
    uint8_t body[REQUEST_BYTES + WILL_DTHREAD_ARGS_MAX] = {WIRE_VERSION, op};
    will_write_le(body + 2, request, 4);
    will_write_le(body + 6, target, 8);
    if (size)
        memcpy(body + REQUEST_BYTES, args, size);
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_TASK_CREATE, entry, version,
                                body, REQUEST_BYTES + size, timeout, done, ctx);
}

uint64_t will_dthread_deadline_ms(const will_dthread_service_t *s) {
    if(s) for(unsigned i=0;i<WILL_SCHED_MAX_TASKS;i++)
        if(s->jobs[i].thread && !s->jobs[i].notified) return s->next_poll;
    return UINT64_MAX;
}
