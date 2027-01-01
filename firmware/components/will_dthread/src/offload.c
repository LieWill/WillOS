#include "offload_internal.h"
#ifdef CONFIG_WILL_CODE_FAULT
#include "willos/wcode/fault.h"
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { JOB_LIMIT = 4, POLL_MS = 10 };
typedef struct {
    will_job_key_t k;
    uint8_t peer;
    bool notified, collected;
    will_local_thread_t thread;
    const will_dthread_binding_t *fn;
    will_dthread_args_t args;
    will_status_t execution;
    will_dthread_outcome_t result;
    struct will_offload *service;
} remote_job_t;
typedef struct {
    will_request_id_t request;
    will_epoch_t epoch;
    uint8_t peer, kind;
    bool notified;
    uint64_t deadline;
    will_offload_notice_done_t done;
    void *ctx;
} notice_t;

struct will_offload {
    will_wcp_t *net;
    will_txn_t *txn;
    will_sched_t *scheduler;
    will_wdsm_memory_t *memory;
    const will_code_catalog_t *catalog;
    const will_code_manifest_t *manifest;
    will_dthread_registry_t registry;
    struct {
        will_epoch_t epoch;
        will_request_id_t last;
        uint64_t seen;
    } watermark[WILL_WCP_MAX_NODES + 1];
    notice_t notices[WILL_SCHED_MAX_TASKS];
    unsigned notice_cursor;
    will_request_id_t next;
    uint32_t storage;
    unsigned priority;
    will_code_space_t *space;
    will_wcode_loader_config_t loader;
    atomic_bool using_space;
    uint64_t next_poll;
    uint32_t completion_epoch;
    bool closing;
    remote_job_t *jobs; /* only serving nodes pay this bound */
};

static bool identify(const will_offload_t *s, const will_dthread_binding_t *b,
                     will_dthread_identity_t *out) {
    uintptr_t pc;
    if (will_wcode_resolve(s->manifest, b->id, b->version, &pc))
        return false;
    const will_code_page_t *p = will_wcode_lookup(s->manifest, pc);
    const will_code_function_t *f = will_wcode_function(s->catalog, b->id);
    const will_code_unit_t *u = f ? will_wcode_unit(s->catalog, f->unit) : NULL;
    if (!p || !u || u->id != p->unit.id || u->abi != p->unit.abi ||
        u->version != p->unit.version || u->provider != p->unit.provider)
        return false;
    *out = (will_dthread_identity_t){.id = b->id,
                                     .version = b->version,
                                     .page = p->unit.id,
                                     .page_version = p->unit.version,
                                     .offset = pc - p->unit.logical_address,
                                     .schema = b->schema,
                                     .abi = p->unit.abi,
                                     .returns = b->returns};
    memcpy(out->build, u->build_id, sizeof(out->build));
    memcpy(out->digest, p->unit.sha256, 32);
    memcpy(out->layout, p->layout, 32);
    return true;
}

will_offload_t *will_offload_open(will_wcp_t *net, will_txn_t *txn,
                                  will_sched_t *sched, will_wdsm_memory_t *mem,
                                  const will_code_catalog_t *cat,
                                  const will_code_manifest_t *manifest,
                                  const will_dthread_registry_t *r,
                                  uint32_t storage, unsigned priority) {
    if (!will_wcp_secure(net) || !txn || !sched || !mem || !r || !r->bindings ||
        !r->count || r->count > WILL_WCODE_MAX_FUNCTIONS ||
        will_wcode_catalog_validate(cat) ||
        will_wcode_manifest_validate(manifest))
        return NULL;
#ifndef CONFIG_WILL_CODE_FAULT
    if (r->serve && r->controlled_fault)
        return NULL;
#endif
    will_offload_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->net = net;
    s->txn = txn;
    s->scheduler = sched;
    s->memory = mem;
    s->catalog = cat;
    s->manifest = manifest;
    s->registry = *r;
    s->priority = priority;
    s->storage = storage;
    atomic_init(&s->using_space, false);
    for (size_t i = 0; i < r->count; ++i) {
        const will_dthread_binding_t *b = &r->bindings[i];
        will_dthread_identity_t identity;
        if (!b->key || !b->schema ||
            (b->returns != WILL_DTHREAD_VALUE &&
             b->returns != WILL_DTHREAD_REF) ||
            !identify(s, b, &identity) || (i && b[-1].id >= b->id) ||
            (r->serve && (b->resources.stack_bytes <
                              (b->paged ? 16384 : WILL_SCHED_MIN_STACK) ||
                          b->resources.max_load_permille > 1000)))
            goto invalid;
        for (size_t j = 0; j < i; ++j)
            if (r->bindings[j].key == b->key)
                goto invalid;
    }
    if (r->serve && !(s->jobs = calloc(JOB_LIMIT, sizeof(*s->jobs))))
        goto invalid;
    return s;
invalid:
    free(s);
    return NULL;
}

will_status_t will_offload_set_space(will_offload_t *s,
                                     will_code_space_t *space,
                                     const will_wcode_loader_config_t *loader) {
#ifdef CONFIG_WILL_CODE_FAULT
    /* The two mappers may not own the same executable window. */
    if (space)
        return WILL_ERR_UNSUPPORTED;
#endif
    if (!s || s->closing || !s->jobs || s->registry.controlled_fault ||
        (!!space != !!loader) ||
        (space && !will_wcode_uses_manifest(space, s->manifest)))
        return WILL_ERR_INVALID;
    for (unsigned i = 0; i < JOB_LIMIT; ++i)
        if (s->jobs[i].peer && s->jobs[i].fn->paged && !s->jobs[i].collected)
            return WILL_ERR_BUSY;
    s->space = space;
    s->loader = loader ? *loader : (will_wcode_loader_config_t){0};
    return WILL_OK;
}

will_status_t will_offload_prepare(will_offload_t *s, uint8_t worker,
                                   will_epoch_t epoch, will_dthread_start_t fn,
                                   const void *args, size_t n,
                                   will_dthread_handle_t *out) {
    if (!s || s->closing || !out || !fn || !will_member_bit(worker) ||
        worker == will_wcp_local_id(s->net) || n > WILL_DTHREAD_ARGS_MAX ||
        (n && !args))
        return WILL_ERR_INVALID;
    if (!epoch) {
        const will_member_view_t *view = will_txn_view(s->txn);
        will_wcp_node_status_t node;
        if (!will_txn_view_ready(s->txn) ||
            !(will_txn_participants(s->txn) & will_member_bit(worker)) ||
            !will_wcp_node_status(s->net, worker, &node) || !node.online ||
            !node.epoch || node.epoch != view->epoch[worker])
            return WILL_ERR_OFFLINE;
        epoch = node.epoch;
    }
    const will_dthread_binding_t *b = NULL;
    for (size_t i = 0; i < s->registry.count; ++i)
        if (s->registry.bindings[i].key == fn) {
            b = &s->registry.bindings[i];
            break;
        }
    if (!b)
        return WILL_ERR_NOT_FOUND;
    if (s->next == UINT32_MAX)
        return WILL_ERR_NO_SPACE; /* no ID reuse this boot */
    will_dthread_handle_t h = {.caller = will_wcp_local_id(s->net),
                               .worker = worker,
                               .caller_epoch = will_wcp_epoch(s->net),
                               .worker_epoch = epoch,
                               .args = {.count = n}};
    if (!identify(s, b, &h.code) || !h.caller_epoch)
        return WILL_ERR_STALE;
    h.request = ++s->next;
    if (n)
        memcpy(h.args.bytes, args, n);
    *out = h;
    return WILL_OK;
}

static void finish_notice(notice_t *n, will_status_t rc) {
    will_offload_notice_done_t done = n->done;
    void *ctx = n->ctx;
    n->done = NULL; n->ctx = NULL; n->deadline = 0;
    if (done) done(rc, ctx);
}
static notice_t *find_notice(will_offload_t *s, const will_dthread_handle_t *h) {
    for (unsigned i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        notice_t *n = &s->notices[i];
        if (n->request == h->request && n->epoch == h->worker_epoch &&
            n->peer == h->worker) return n;
    }
    return NULL;
}
will_status_t will_offload_wait_notice(will_offload_t *s,
    const will_dthread_handle_t *h, uint32_t timeout, will_offload_notice_done_t done,
    void *ctx) {
    if (!s || !h || !h->request || !timeout || !done ||
        !will_member_bit(h->worker) || h->worker == h->caller ||
        h->caller != will_wcp_local_id(s->net) ||
        h->caller_epoch != will_wcp_epoch(s->net)) return WILL_ERR_INVALID;
    if (s->closing) return WILL_ERR_CANCELLED;
    notice_t *n = find_notice(s, h);
    if (!n) return WILL_ERR_NOT_FOUND;
    if (n->notified) { done(WILL_OK, ctx); return WILL_OK; }
    if (n->done) return WILL_ERR_BUSY;
    uint64_t now = will_wcp_now_ms(s->net);
    if (UINT64_MAX - now < timeout) return WILL_ERR_INVALID;
    n->deadline = now + timeout;
    n->ctx = ctx; n->done = done;
    return WILL_OK;
}

will_wcp_status_t will_offload_send(will_offload_t *s, will_wcp_rpc_t *rpc,
                                    const will_dthread_handle_t *h, unsigned op,
                                    uint32_t timeout, will_wcp_rpc_done_t done,
                                    void *ctx) {
    if (!s || !h || !rpc || !done || !timeout || !h->request ||
        !h->worker_epoch || h->caller != will_wcp_local_id(s->net) ||
        h->caller_epoch != will_wcp_epoch(s->net) ||
        !will_member_bit(h->worker) || h->worker == h->caller ||
        h->args.count > WILL_DTHREAD_ARGS_MAX || op < WILL_DTHREAD_CREATE ||
        op > WILL_DTHREAD_FORGET)
        return WILL_WCP_INVALID;
    const will_member_view_t *view = will_txn_view(s->txn);
    will_wcp_node_status_t node;
    if (s->closing || !will_txn_view_ready(s->txn) ||
        view->epoch[h->caller] != h->caller_epoch ||
        !(will_txn_participants(s->txn) & will_member_bit(h->worker)) ||
        !will_wcp_node_status(s->net, h->worker, &node) || !node.online ||
        node.epoch != h->worker_epoch ||
        view->epoch[h->worker] != h->worker_epoch)
        return WILL_WCP_OFFLINE;
    uint8_t buf[REQUEST_SIZE + IDENTITY_SIZE + WILL_DTHREAD_ARGS_MAX] = {V2,
                                                                         op};
    will_write_le(buf + 4, h->request, 4);
    will_write_le(buf + 8, h->caller_epoch, 8);
    will_write_le(buf + 16, h->worker_epoch, 8);
    size_t n = REQUEST_SIZE;
    if (op == WILL_DTHREAD_CREATE) {
        will_offload_identity_wire(buf + n, &h->code);
        n += IDENTITY_SIZE;
        memcpy(buf + n, h->args.bytes, h->args.count);
        n += h->args.count;
    }
    will_wcp_status_t rc =
        will_wcp_rpc_request(rpc, h->worker, WILL_WCP_TASK_CREATE,
                             op == WILL_DTHREAD_CREATE ? h->code.id : 0,
                             op == WILL_DTHREAD_CREATE ? h->code.version : 0,
                             buf, n, timeout, done, ctx);
    if (rc == WILL_WCP_OK &&
        (op == WILL_DTHREAD_CREATE || op == WILL_DTHREAD_FORGET)) {
        unsigned i = 0;
        while (i < WILL_SCHED_MAX_TASKS &&
               (s->notices[i].request != h->request ||
                s->notices[i].epoch != h->worker_epoch ||
                s->notices[i].peer != h->worker))
            ++i;
        if (op == WILL_DTHREAD_FORGET && i < WILL_SCHED_MAX_TASKS) {
            finish_notice(&s->notices[i], WILL_ERR_CANCELLED);
            s->notices[i] = (notice_t){0};
        }
        if (op == WILL_DTHREAD_CREATE && i == WILL_SCHED_MAX_TASKS) {
            for (i = 0; i < WILL_SCHED_MAX_TASKS && s->notices[i].request;
                 ++i) {
            }
            if (i == WILL_SCHED_MAX_TASKS)
                i = s->notice_cursor++ % WILL_SCHED_MAX_TASKS;
            finish_notice(&s->notices[i], WILL_ERR_NOT_FOUND);
            s->notices[i] = (notice_t){.request = h->request,
                .peer = h->worker, .epoch = h->worker_epoch,
                .kind = h->code.returns};
        }
    }
    return rc;
}
/* A notification is optional, strictly correlated, never an unsolicited
 * grant. REAP is authoritative even if the bounded notification window wraps.
 */
bool will_offload_notify(will_offload_t *s, const will_wcp_message_t *m,
                         will_epoch_t epoch,
                         will_dthread_completion_v2_t notify, void *ctx) {
    will_dthread_outcome_t r;
    if (!s || !m || m->type != WILL_WCP_TASK_NOTIFY ||
        !will_offload_decode_wire(
            (will_job_key_t){m->transaction, will_wcp_epoch(s->net), epoch},
            m->data, m->length, &r) ||
        r.terminal == WILL_DTHREAD_PENDING)
        return false;
    for (unsigned i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        if (s->notices[i].request != m->transaction ||
            s->notices[i].peer != m->peer || s->notices[i].epoch != epoch)
            continue;
        if (r.terminal == WILL_DTHREAD_SUCCESS &&
            r.value.kind != s->notices[i].kind)
            return false;
        if (!s->notices[i].notified) {
            s->notices[i].notified = true;
            finish_notice(&s->notices[i], WILL_OK);
            if (notify)
                notify(ctx, m->peer, epoch, m->transaction, &r);
        }
        return true;
    }
    return false;
}
static bool retired(const will_offload_t *s, uint8_t peer, will_job_key_t k) {
    if (s->watermark[peer].epoch != k.origin ||
        k.request > s->watermark[peer].last)
        return false;
    uint32_t delta = s->watermark[peer].last - k.request;
    return delta >= 64 || (s->watermark[peer].seen & (UINT64_C(1) << delta));
}
static void accept_request(will_offload_t *s, uint8_t peer, will_job_key_t k) {
    if (s->watermark[peer].epoch != k.origin) {
        s->watermark[peer].epoch = k.origin;
        s->watermark[peer].last = k.request;
        s->watermark[peer].seen = 1;
    } else if (k.request > s->watermark[peer].last) {
        uint32_t delta = k.request - s->watermark[peer].last;
        s->watermark[peer].seen =
            (delta >= 64 ? 0 : s->watermark[peer].seen << delta) | 1;
        s->watermark[peer].last = k.request;
    } else
        s->watermark[peer].seen |= UINT64_C(1)
                                   << (s->watermark[peer].last - k.request);
}

typedef struct {
    remote_job_t *job;
    will_sched_control_t *control;
} call_t;
static will_status_t mapped_entry(uintptr_t pc, void *ctx) {
    call_t *c = ctx;
    return ((will_dthread_start_t)pc)(c->control, &c->job->args,
                                      &c->job->result.value);
}
static uint32_t worker(will_sched_control_t *control, void *ctx) {
    remote_job_t *j = ctx;
    will_offload_t *s = j->service;
    if (!will_sched_checkpoint(control)) {
        j->execution = WILL_ERR_CANCELLED;
        return 0;
    }
    if (j->fn->paged) {
#ifdef CONFIG_WILL_CODE_FAULT
        if (s->registry.controlled_fault) {
            call_t call = {j, control};
#if defined(CONFIG_WILL_CODE_TRAP) && defined(CONFIG_WILL_C61_MMU_16K)
            will_dthread_identity_t identity;
            if (!identify(s, j->fn, &identity))
                j->execution = WILL_ERR_STALE;
            else
                j->execution = will_wcode_execute_scope(
                    s->manifest, identity.id, identity.version, identity.abi,
                    mapped_entry, &call);
#else
            j->execution = will_wcode_controlled_call(
                s->manifest, j->fn->id, j->fn->version, mapped_entry, &call);
#endif
            return 0; /* never rerun via stub after a partial execution */
        }
#endif
        bool idle = false;
        if (!atomic_compare_exchange_strong(&s->using_space, &idle, true))
            j->execution = WILL_ERR_BUSY;
        else {
            call_t call = {j, control};
            j->execution = will_wcode_stub_call(
                s->space, s->manifest, s->catalog, j->fn->id, j->fn->version,
                &s->loader, mapped_entry, &call);
            atomic_store(&s->using_space, false);
        }
    } else
        j->execution = j->fn->key(control, &j->args, &j->result.value);
    return 0;
}

static void collect(will_offload_t *s, remote_job_t *j) {
    if (j->collected)
        return;
    will_local_state_t state;
    uint32_t unused;
    if (will_sched_query(s->scheduler, j->thread, &state, &unused) != WILL_OK ||
        (state != WILL_THREAD_COMPLETE && state != WILL_THREAD_CANCELLED))
        return;
    /* The scheduler's terminal publication is the worker/owner barrier. */
    if (will_sched_reap(s->scheduler, j->thread) != WILL_OK)
        return;
    will_dthread_value_t *v = &j->result.value;
    will_status_t rc =
        state == WILL_THREAD_CANCELLED ? WILL_ERR_CANCELLED : j->execution;
    if (rc == WILL_OK &&
        (v->kind != j->fn->returns || v->count > WILL_DTHREAD_VALUE_MAX))
        rc = WILL_ERR_INVALID;
    if (rc == WILL_OK && v->kind == WILL_DTHREAD_REF) {
        uint8_t check;
        /* Even a bare reference must name an allocated, generation-matched,
         * locally readable page. Do not trust worker-provided snapshot bytes.
         */
        rc = will_mem_read(s->memory, v->ref, 0, v->count ? v->bytes : &check,
                           v->count ? v->count : 1);
    }
    if (rc != WILL_OK)
        *v = (will_dthread_value_t){0};
    j->result.terminal = rc == WILL_OK              ? WILL_DTHREAD_SUCCESS
                         : rc == WILL_ERR_CANCELLED ? WILL_DTHREAD_CANCELLED
                                                    : WILL_DTHREAD_FAILED;
    j->result.error = rc;
    j->result.thread = j->thread;
    j->collected = true;
}

void will_offload_poll(will_offload_t *s, uint64_t now) {
    if (!s) return;
    /* Caller-only runtimes also own bounded notice waiters. Ignore hints
     * from an earlier worker boot, even when the job's result is retained. */
    const will_member_view_t *view = will_txn_view(s->txn);
    for (unsigned i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        notice_t *n = &s->notices[i];
        if (!n->request) continue;
        if (s->closing || (view->epoch[n->peer] && view->epoch[n->peer] != n->epoch)) {
            finish_notice(n, s->closing ? WILL_ERR_CANCELLED : WILL_ERR_STALE);
            *n = (notice_t){0};
        } else if (n->done && now >= n->deadline)
            finish_notice(n, WILL_ERR_TIMEOUT);
    }
    if (!s->jobs) return;
    uint32_t completion = will_sched_completion_epoch(s->scheduler);
    if (!s->closing && now < s->next_poll && completion == s->completion_epoch)
        return;
    s->completion_epoch = completion;
    s->next_poll = now + POLL_MS;
    const will_member_view_t *v = will_txn_view(s->txn);
    for (unsigned i = 0; i < JOB_LIMIT; ++i) {
        remote_job_t *j = &s->jobs[i];
        if (!j->peer)
            continue;
        bool orphan = s->closing ||
                      (v->epoch[j->peer] && v->epoch[j->peer] != j->k.origin);
        if (orphan && !j->collected)
            will_sched_cancel(s->scheduler, j->thread);
        collect(s, j);
        if (!j->collected)
            continue;
        if (orphan) {
            *j = (remote_job_t){0};
            continue;
        }
        if (j->notified || !will_txn_view_ready(s->txn))
            continue;
        uint8_t b[OUTCOME_MAX];
        size_t n = will_offload_encode_outcome(b, j->k, &j->result);
        const will_wcp_options_t o = {WILL_WCP_P1, true, j->k.request};
        j->notified = will_wcp_send(s->net, j->peer, WILL_WCP_TASK_NOTIFY, b, n,
                                    &o, NULL, NULL, NULL) == WILL_WCP_OK;
    }
}
uint64_t will_offload_deadline(const will_offload_t *s) {
    if (!s) return UINT64_MAX;
    uint64_t due = UINT64_MAX;
    for (unsigned i = 0; i < WILL_SCHED_MAX_TASKS; ++i)
        if (s->notices[i].done && s->notices[i].deadline < due)
            due = s->notices[i].deadline;
    if (s->jobs)
        for (unsigned i = 0; i < JOB_LIMIT; ++i)
            if (s->jobs[i].peer &&
                (!s->jobs[i].collected || !s->jobs[i].notified)) {
                if (s->next_poll < due) due = s->next_poll;
                break;
            }
    return due;
}
will_status_t will_offload_close(will_offload_t *s) {
    if (!s)
        return WILL_OK;
    s->closing = true;
    will_offload_poll(s, 0);
    if (s->jobs)
        for (unsigned i = 0; i < JOB_LIMIT; ++i)
            if (s->jobs[i].peer)
                return WILL_ERR_BUSY;
    free(s->jobs);
    free(s);
    return WILL_OK;
}

will_wcp_rpc_result_t will_offload_provider(will_offload_t *s, uint8_t peer,
                                            uint64_t obj, uint32_t ver,
                                            const uint8_t *in, size_t n,
                                            uint8_t *out, size_t cap,
                                            size_t *used) {
    if (!s || s->closing || !s->jobs || !in || !out || !used ||
        !will_member_bit(peer) || n < REQUEST_SIZE || in[0] != V2 || in[2] ||
        in[3] || cap < OUTCOME_MAX)
        return WILL_WCP_RPC_DENIED;
    const unsigned op = in[1];
    const will_job_key_t k = {will_read_le(in + 4, 4), will_read_le(in + 8, 8),
                              will_read_le(in + 16, 8)};
    if (!k.request || !k.origin || !k.target || op < WILL_DTHREAD_CREATE ||
        op > WILL_DTHREAD_FORGET ||
        (op == WILL_DTHREAD_CREATE
             ? (!obj || obj > UINT32_MAX || !ver ||
                n < REQUEST_SIZE + IDENTITY_SIZE ||
                n > REQUEST_SIZE + IDENTITY_SIZE + WILL_DTHREAD_ARGS_MAX)
             : (obj || ver || n != REQUEST_SIZE)))
        return WILL_WCP_RPC_DENIED;
    will_dthread_outcome_t r = {0};
    will_wcp_node_status_t node;
    const will_member_view_t *v = will_txn_view(s->txn);
    if (!will_txn_view_ready(s->txn) ||
        !(will_txn_participants(s->txn) & will_member_bit(peer)) ||
        !will_wcp_node_status(s->net, peer, &node) || !node.online) {
        r.status = WILL_ERR_OFFLINE;
        goto reply;
    }
    if (k.target != will_wcp_epoch(s->net) ||
        v->epoch[will_wcp_local_id(s->net)] != k.target ||
        k.origin != node.epoch || k.origin != v->epoch[peer]) {
        r.status = WILL_ERR_STALE;
        goto reply;
    }
    remote_job_t *j = NULL, *empty = NULL;
    for (unsigned i = 0; i < JOB_LIMIT; ++i) {
        remote_job_t *p = s->jobs + i;
        if (!empty && !p->peer)
            empty = p;
        if (p->peer == peer && p->k.origin == k.origin &&
            p->k.request == k.request)
            j = p;
    }
    if (op == WILL_DTHREAD_CREATE) {
        const will_dthread_binding_t *b = NULL;
        for (size_t i = 0; i < s->registry.count; ++i)
            if (s->registry.bindings[i].id == obj &&
                s->registry.bindings[i].version == ver) {
                b = s->registry.bindings + i;
                break;
            }
        will_dthread_identity_t identity;
        uint8_t expected[IDENTITY_SIZE];
        if (!b || !identify(s, b, &identity)) {
            r.status = WILL_ERR_NOT_FOUND;
            goto reply;
        }
        will_offload_identity_wire(expected, &identity);
        if (memcmp(expected, in + REQUEST_SIZE, sizeof(expected))) {
            r.status = WILL_ERR_STALE;
            goto reply;
        }
        size_t a = n - REQUEST_SIZE - IDENTITY_SIZE;
        const uint8_t *args = in + REQUEST_SIZE + IDENTITY_SIZE;
        if (j && (j->fn != b || j->args.count != a ||
                  memcmp(j->args.bytes, args, a))) {
            r.status = WILL_ERR_REJECTED;
            goto reply;
        }
        if (!j) {
            if (retired(s, peer, k)) {
                r.status = WILL_ERR_STALE;
                goto reply;
            }
            if (!empty) {
                r.status = WILL_ERR_NO_SPACE;
                goto reply;
            }
            if (b->paged && !s->space) {
#ifdef CONFIG_WILL_CODE_FAULT
                if (s->registry.controlled_fault) {
                    if (!will_wcode_faultable()) {
                        r.status = WILL_ERR_BUSY;
                        goto reply;
                    }
                } else
#endif
                {
                    r.status = WILL_ERR_UNSUPPORTED;
                    goto reply;
                }
            }
            j = empty;
            *j = (remote_job_t){.k = k,
                                .peer = peer,
                                .fn = b,
                                .args = {.count = a},
                                .service = s};
            memcpy(j->args.bytes, args, a);
            r.status = will_sched_spawn(s->scheduler, &b->resources, s->storage,
                                        s->priority, worker, j, &j->thread);
            if (r.status) {
                *j = (remote_job_t){0};
                goto reply;
            }
            accept_request(s, peer, k);
            s->next_poll = 0;
        }
    } else if (!j) {
        r.status = retired(s, peer, k)
                       ? (op == WILL_DTHREAD_FORGET ? WILL_OK : WILL_ERR_STALE)
                       : WILL_ERR_NOT_FOUND;
        goto reply;
    }
    collect(s, j);
    r.thread = j->thread;
    if (op == WILL_DTHREAD_FORGET) {
        if (!j->collected)
            r.status = WILL_ERR_BUSY;
        else
            *j = (remote_job_t){
                0}; /* only after caller explicitly acknowledges safe capture */
    } else if (j->collected)
        r = j->result;
    else if (op == WILL_DTHREAD_CANCEL)
        r.status = will_sched_cancel(s->scheduler, j->thread);
    else if (op == WILL_DTHREAD_REAP)
        r.status = WILL_ERR_BUSY;
reply:
    *used = will_offload_encode_outcome(out, k, &r);
    return WILL_WCP_RPC_OK;
}
