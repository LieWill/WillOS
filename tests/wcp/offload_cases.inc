/* Two authenticated WCP runtimes. The app, simulated RTOS worker and owner
 * pump are distinct host threads; no radio owner ever executes user code. */
#include "willos/runtime/pthread.h"
#include <sched.h>
#include <sys/mman.h>

static will_mem_ref_t off_ref;
static atomic_uint off_calls, off_gate, off_done;
static unsigned off_notified;
static bool off_corrupt;
static will_dthread_outcome_t off_notification;
static const char *off_case;
static will_code_space_t *off_space;
static uint8_t off_flash[WILL_CODE_STORAGE_BYTES], off_page[WILL_CODE_SIZE];

static will_status_t off_echo(will_sched_control_t *control,
                              const will_dthread_args_t *in,
                              will_dthread_value_t *out) {
    assert(will_runtime_application_task(nodes[2].runtime) &&
           will_sched_checkpoint(control));
    ++off_calls;
    *out =
        (will_dthread_value_t){.kind = WILL_DTHREAD_VALUE, .count = in->count};
    memcpy(out->bytes, in->bytes, in->count);
    if (in->count == 1 && in->bytes[0] == 200)
        return WILL_ERR_IO;
    if (in->count == 1 && in->bytes[0] == 201)
        out->count = 129;
    if (in->count == 1 && in->bytes[0] == 202)
        out->kind = WILL_DTHREAD_REF;
    return WILL_OK;
}
static will_status_t off_reference(will_sched_control_t *c,
                                   const will_dthread_args_t *in,
                                   will_dthread_value_t *out) {
    assert(will_runtime_application_task(nodes[2].runtime) &&
           will_sched_checkpoint(c));
    ++off_calls;
    *out = (will_dthread_value_t){
        .kind = WILL_DTHREAD_REF, .ref = off_ref, .count = 8};
    memset(out->bytes, 0xec, 8); /* must be ignored by owner */
    if (in->count)
        out->ref.generation++;
    return WILL_OK;
}
static will_status_t off_symbol(will_sched_control_t *c,
                                const will_dthread_args_t *a,
                                will_dthread_value_t *v) {
    (void)c;
    (void)a;
    (void)v;
    assert(!"must execute verified mapped image, not the key");
    return WILL_ERR_IO;
}
static will_status_t off_unknown(will_sched_control_t *c,
                                 const will_dthread_args_t *a,
                                 will_dthread_value_t *v) {
    (void)c;
    (void)a;
    (void)v;
    return WILL_OK;
}
#if defined(__linux__) && defined(__x86_64__)
/* Position-independent leaf fixture, no runtime calls, escaped pointers or data
 * relocations. */
__attribute__((used, noinline, section("will_offload_leaf"),
               no_sanitize("address", "undefined"))) static will_status_t
off_leaf(will_sched_control_t *c, const will_dthread_args_t *in,
         will_dthread_value_t *o) {
    (void)c;
    o->kind = WILL_DTHREAD_VALUE;
    o->count = 1;
    o->bytes[0] = in->bytes[0] + 7;
    return WILL_OK;
}
extern const uint8_t __start_will_offload_leaf[], __stop_will_offload_leaf[];
#endif

static void off_notify(void *ctx, uint8_t peer, will_epoch_t epoch,
                       uint32_t req, const will_dthread_outcome_t *o) {
    (void)ctx;
    assert(peer == 2 && epoch == 1 && req);
    off_notification = *o;
    ++off_notified;
}
static bool off_rd(void *c, unsigned a, void *b, size_t n) {
    (void)c;
    assert(a + n <= sizeof off_flash);
    memcpy(b, off_flash + a, n);
    return true;
}
static bool off_wr(void *c, unsigned a, const void *b, size_t n) {
    (void)c;
    assert(a + n <= sizeof off_flash);
    memcpy(off_flash + a, b, n);
    return true;
}
static bool off_er(void *c, unsigned a, size_t n) {
    (void)c;
    assert(a + n <= sizeof off_flash);
    memset(off_flash + a, 255, n);
    return true;
}
static bool off_map(void *c, unsigned a, uintptr_t va) {
    (void)c;
    assert(va == WILL_CODE_BASE);
    void *p = (void *)va;
    if (mprotect(p, WILL_CODE_SIZE, PROT_READ | PROT_WRITE))
        return false;
    memcpy(p, off_flash + a, WILL_CODE_SIZE);
    return !mprotect(p, WILL_CODE_SIZE, PROT_READ | PROT_EXEC);
}
static bool off_unmap(void *c, uintptr_t va) {
    (void)c;
    return !mprotect((void *)va, WILL_CODE_SIZE, PROT_NONE);
}
typedef struct {
    const will_code_page_t *page;
    unsigned k, n;
    uint8_t *dest;
    atomic_bool ready;
    will_status_t rc;
} off_pull_t;
static void off_got(will_wcp_rpc_result_t rc, const uint8_t *b, size_t n,
                    void *ctx) {
    off_pull_t *p = ctx;
    p->rc = rc == WILL_WCP_RPC_OK && n == p->n ? WILL_OK : WILL_ERR_IO;
    if (!p->rc)
        memcpy(p->dest, b, n);
    atomic_store(&p->ready, true);
}
static void off_pull_owner(will_runtime_t *r, void *ctx) {
    off_pull_t *p = ctx;
    if (!r || will_runtime_page_request(r, p->page, p->k, p->n, 1000, off_got,
                                        p) != WILL_WCP_OK)
        off_got(WILL_WCP_RPC_LINK, NULL, 0, p);
}
static will_status_t off_pull(void *ctx, const will_code_page_t *page,
                              unsigned k, void *out, unsigned n) {
    will_runtime_t *r = ctx;
    assert(will_runtime_application_task(r));
    off_pull_t p = {.page = page, .k = k, .n = n, .dest = out};
    atomic_init(&p.ready, false);
    assert(will_runtime_post(r, off_pull_owner, &p) == WILL_OK);
    while (!atomic_load(&p.ready))
        sched_yield();
    if (off_corrupt && !p.rc)
        p.dest[0] ^= 1;
    return p.rc;
}
static void *off_tick(void *s) {
    sched_fake_tick(s);
    return NULL;
}

static void *off_app(void *ctx) {
    (void)ctx;
    will_runtime_t *r = nodes[1].runtime;
    will_pthread_t t = {0};
    will_dthread_outcome_t out = {0};
    uint8_t bytes[128];
    for (unsigned i = 0; i < 128; ++i)
        bytes[i] = i;
    if (!strcmp(off_case, "shutdown")) {
        assert(will_pthread_create(r, &t, 2, 1, off_echo, bytes, 4, 30) ==
                   WILL_ERR_TIMEOUT &&
               !t.handle.request);
        goto finished;
    }
    if (!strcmp(off_case, "offline")) {
        assert(will_pthread_create(r, &t, 2, 1, off_echo, bytes, 4, 50) ==
                   WILL_ERR_TIMEOUT &&
               t.handle.request);
        assert(!atomic_load(&off_calls));
        atomic_store(&off_gate, 1); /* resume same peer boot */
        assert(!will_pthread_join(r, &t, &out, 2000) &&
               out.terminal == WILL_DTHREAD_SUCCESS);
        assert(out.value.count == 4 && !memcmp(bytes, out.value.bytes, 4) &&
               off_calls == 1);
        goto finished;
    }
    if (!strcmp(off_case, "app")) {
        assert(will_pthread_create(r, &t, 2, 1, off_unknown, NULL, 0, 1000) ==
                   WILL_ERR_NOT_FOUND &&
               !t.handle.request);
        assert(will_pthread_create(r, &t, 2, 1, off_echo, bytes, 129, 100) ==
                   WILL_ERR_INVALID &&
               !t.handle.request);
        for (unsigned i = 0; i < 5; ++i) {
            size_t n = i == 0 ? 0 : i == 1 ? 128 : 1;
            if (i >= 2)
                bytes[0] = 198 + i; /* IO, oversize, wrong result kind */
            t = (will_pthread_t){0};
            assert(!will_pthread_create(r, &t, 2, 0, off_echo, bytes, n, 1200));
            assert(!will_pthread_join(r, &t, &out, 1200));
            if (i < 2)
                assert(out.terminal == WILL_DTHREAD_SUCCESS &&
                       out.value.count == n &&
                       !memcmp(out.value.bytes, bytes, n));
            else
                assert(out.terminal == WILL_DTHREAD_FAILED &&
                       out.value.kind == WILL_DTHREAD_NONE &&
                       out.error == (i == 2 ? WILL_ERR_IO : WILL_ERR_INVALID));
            will_dthread_outcome_t again;
            assert(!will_pthread_join(r, &t, &again, 100) &&
                   again.thread == out.thread &&
                   again.terminal == out.terminal &&
                   !will_pthread_release(r, &t, 500));
        }
    } else if (!strcmp(off_case, "notify_event") || !strcmp(off_case, "notify_loss")) {
        assert(!will_pthread_create(r, &t, 2, 1, off_echo, bytes, 4, 1000));
        assert(!will_pthread_join(r, &t, &out, 1500));
        assert(out.terminal == WILL_DTHREAD_SUCCESS && out.value.count == 4 &&
               !memcmp(out.value.bytes, bytes, 4) && off_calls == 1);
        /* The background cleanup never writes the caller's handle. Explicit
         * release remains idempotent even if the posted FORGET already ran. */
        assert(t.joined && !t.released);
        assert(!will_pthread_release(r, &t, 500) && t.released);
    } else if (!strcmp(off_case, "timeout") || !strcmp(off_case, "cancel")) {
        assert(!will_pthread_create(r, &t, 2, 1, off_echo, bytes, 4, 1000));
        if (!strcmp(off_case, "timeout")) {
            assert(will_pthread_join(r, &t, &out, 45) == WILL_ERR_TIMEOUT);
            assert(out.terminal == WILL_DTHREAD_UNKNOWN && !t.joined &&
                   !atomic_load(&off_calls));
        } else {
            assert(!will_pthread_cancel(r, &t, 1000));
            assert(!will_pthread_cancel(r, &t, 1000));
        }
        atomic_store(&off_gate, 1);
        assert(!will_pthread_join(r, &t, &out, 1500));
        assert(out.terminal == (!strcmp(off_case, "timeout")
                                    ? WILL_DTHREAD_SUCCESS
                                    : WILL_DTHREAD_CANCELLED));
    } else if (!strcmp(off_case, "reference")) {
        for (unsigned bad = 0; bad < 2; ++bad) {
            t = (will_pthread_t){0};
            assert(!will_pthread_create(r, &t, 2, 1, off_reference, bytes, bad,
                                        1000));
            assert(!will_pthread_join(r, &t, &out, 1000));
            if (!bad)
                assert(out.terminal == WILL_DTHREAD_SUCCESS &&
                       out.value.kind == WILL_DTHREAD_REF &&
                       out.value.ref.address == off_ref.address &&
                       out.value.ref.generation == off_ref.generation &&
                       out.value.count == 8 &&
                       !memcmp(out.value.bytes, "snapshot", 8));
            else
                assert(out.terminal == WILL_DTHREAD_FAILED &&
                       out.error == WILL_ERR_STALE &&
                       out.value.kind == WILL_DTHREAD_NONE);
        }
    } else if (!strcmp(off_case, "paged")) {
        for (unsigned i = 0; i < 3; ++i) {
            /* First install intentionally fails integrity; no direct
             * fallback/reexecution. */
            t = (will_pthread_t){0};
            bytes[0] = 35;
            assert(
                !will_pthread_create(r, &t, 2, 1, off_symbol, bytes, 1, 2000));
            assert(!will_pthread_join(r, &t, &out, 2000));
            if (!i) {
                assert(out.terminal == WILL_DTHREAD_FAILED);
                atomic_store(&off_gate, 1);
            } else
                assert(out.terminal == WILL_DTHREAD_SUCCESS &&
                       out.value.count == 1 && out.value.bytes[0] == 42);
        }
    } else
        assert(0);
finished:
    atomic_store(&off_done, 1);
    return NULL;
}
typedef struct {
    will_dthread_handle_t h;
    will_dthread_outcome_t o;
    uint8_t wire[200];
    size_t n;
    unsigned calls;
} off_rpc_t;
static void off_replied(will_wcp_rpc_result_t st, const uint8_t *b, size_t n,
                        void *ctx) {
    off_rpc_t *x = ctx;
    assert(st == WILL_WCP_RPC_OK && n <= sizeof(x->wire) &&
           will_dthread_decode_outcome(&x->h, b, n, &x->o));
    memcpy(x->wire, b, n);
    x->n = n;
    ++x->calls;
}
static void off_send(off_rpc_t *x, unsigned op) {
    unsigned calls = x->calls;
    assert(!will_offload_send(will_runtime_offload(nodes[1].runtime),
                              will_runtime_rpc(nodes[1].runtime), &x->h, op,
                              400, off_replied, x));
    advance(100);
    assert(x->calls == calls + 1);
}
static void off_lost(will_wcp_rpc_result_t status, const uint8_t *b, size_t n,
                     void *ctx) {
    (void)b;
    (void)n;
    assert(status == WILL_WCP_RPC_TIMEOUT || status == WILL_WCP_RPC_LINK);
    ++*(unsigned *)ctx;
}
static void off_loss(void) {
    off_rpc_t old = {0}, newer = {0};
    unsigned seen = 0;
    will_runtime_t *r = nodes[1].runtime, *dst = nodes[2].runtime;
    will_offload_t *s = will_runtime_offload(r);
    will_wcp_rpc_t *rpc = will_runtime_rpc(r);
    assert(!will_offload_prepare(s, 2, 1, off_echo, NULL, 0, &old.h));
    assert(!will_offload_prepare(s, 2, 1, off_echo, NULL, 0, &newer.h));
    drop_forever =
        WILL_WCP_TASK_RESULT; /* CREATE executes, caller hears nothing */
    assert(!will_offload_send(s, rpc, &newer.h, WILL_DTHREAD_CREATE, 80,
                              off_lost, &seen));
    advance(120);
    assert(seen == 1 && sched_fake_started(will_runtime_scheduler(dst)) == 1);
    pthread_t w;
    assert(!pthread_create(&w, NULL, off_tick, will_runtime_scheduler(dst)));
    assert(!pthread_join(w, NULL));
    advance(30);
    drop_forever = 0;
    off_send(&newer, WILL_DTHREAD_CREATE);
    assert(newer.o.terminal == WILL_DTHREAD_SUCCESS && off_calls == 1);
    drop_forever = WILL_WCP_TASK_RESULT; /* first REAP reply is also lost */
    assert(!will_offload_send(s, rpc, &newer.h, WILL_DTHREAD_REAP, 80, off_lost,
                              &seen));
    advance(150);
    assert(seen == 2);
    drop_forever = 0;
    off_send(&newer, WILL_DTHREAD_REAP);
    assert(newer.o.terminal == WILL_DTHREAD_SUCCESS);
    off_send(&newer, WILL_DTHREAD_FORGET);
    /* A delayed admission reordered behind the newer request is still legal. */
    off_send(&old, WILL_DTHREAD_CREATE);
    assert(old.o.status == WILL_OK && old.o.thread != newer.o.thread);
    assert(!pthread_create(&w, NULL, off_tick, will_runtime_scheduler(dst)));
    assert(!pthread_join(w, NULL));
    off_send(&old, WILL_DTHREAD_REAP);
    assert(old.o.terminal == WILL_DTHREAD_SUCCESS && off_calls == 2);
    off_send(&old, WILL_DTHREAD_FORGET);
}
static void off_replay(bool wire) {
    off_rpc_t a = {0}, b = {0};
    will_runtime_t *r = nodes[1].runtime;
    uint8_t data[4] = {4, 3, 2, 1};
    assert(!will_offload_prepare(will_runtime_offload(r), 2, 1, off_echo, data,
                                 4, &a.h));
    duplicate_type = WILL_WCP_TASK_CREATE;
    a.h.code.abi++;
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_ERR_STALE);
    --a.h.code.abi;
    a.h.code.offset += 2;
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_ERR_STALE);
    a.h.code.offset -= 2;
    a.h.code.digest[3] ^= 4;
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_ERR_STALE);
    a.h.code.digest[3] ^= 4;
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_OK);
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_OK);
    a.h.args.bytes[0]++;
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_ERR_REJECTED);
    --a.h.args.bytes[0];
    assert(sched_fake_started(will_runtime_scheduler(nodes[2].runtime)) == 1);
    off_send(&a, WILL_DTHREAD_REAP);
    assert(a.o.status == WILL_ERR_BUSY);
    drop_forever = wire ? 0 : WILL_WCP_TASK_NOTIFY;
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, off_tick,
                           will_runtime_scheduler(nodes[2].runtime)));
    assert(!pthread_join(worker, NULL));
    advance(60);
    off_send(&a, WILL_DTHREAD_REAP);
    assert(a.o.terminal == WILL_DTHREAD_SUCCESS && a.o.value.count == 4);
    if (wire) {
        assert(off_notified && off_notification.thread == a.o.thread &&
               !memcmp(off_notification.value.bytes, a.o.value.bytes, 4));
        will_dthread_outcome_t out;
        uint8_t raw[201];
        assert(a.n == 36);
        memcpy(raw, a.wire, a.n);
        for (size_t i = 0; i < a.n; ++i)
            assert(!will_dthread_decode_outcome(&a.h, raw, i, &out));
        assert(!will_dthread_decode_outcome(&a.h, raw, a.n + 1, &out));
        const unsigned positions[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 20};
        for (unsigned i = 0; i < sizeof positions / sizeof positions[0]; ++i) {
            unsigned k = positions[i];
            raw[k] ^= 0xff;
            assert(!will_dthread_decode_outcome(&a.h, raw, a.n, &out));
            raw[k] ^= 0xff;
        }
        will_wcp_message_t notification = {.type = WILL_WCP_TASK_NOTIFY,
                                           .peer = 2,
                                           .transaction = a.h.request,
                                           .data = raw,
                                           .length = a.n};
        unsigned delivered = off_notified;
        assert(will_offload_notify(will_runtime_offload(r), &notification, 1,
                                   off_notify, NULL));
        assert(delivered == off_notified); /* duplicate */
        ++notification.transaction;
        raw[8]++;
        assert(!will_offload_notify(will_runtime_offload(r), &notification, 1,
                                    off_notify, NULL));
        raw[8]--;
        a.h.code.returns = WILL_DTHREAD_REF;
        assert(!will_dthread_decode_outcome(&a.h, raw, a.n, &out));
        a.h.code.returns = WILL_DTHREAD_VALUE;
    } else {
        assert(!off_notified);
        assert(!will_offload_prepare(will_runtime_offload(r), 2, 1, off_echo,
                                     data, 4, &b.h));
        off_send(&b, WILL_DTHREAD_CREATE);
        assert(!pthread_create(&worker, NULL, off_tick,
                               will_runtime_scheduler(nodes[2].runtime)));
        assert(!pthread_join(worker, NULL));
        off_send(&b, WILL_DTHREAD_REAP);
        off_send(&b, WILL_DTHREAD_FORGET);
        /* Result A survives a different, later successful REAP and FORGET. */
        off_send(&a, WILL_DTHREAD_REAP);
        assert(a.o.terminal == WILL_DTHREAD_SUCCESS);
    }
    drop_forever = 0;
    off_send(&a, WILL_DTHREAD_FORGET);
    off_send(&a, WILL_DTHREAD_FORGET);
    off_send(&a, WILL_DTHREAD_CREATE);
    assert(a.o.status == WILL_ERR_STALE);
    ++a.h.caller_epoch;
    assert(will_offload_send(will_runtime_offload(r), will_runtime_rpc(r), &a.h,
                             WILL_DTHREAD_REAP, 50, off_replied,
                             &a) == WILL_WCP_INVALID);
}
static void test_offload(const char *scenario) {
    master = 1;
    size = 2;
    off_case = scenario;
    will_code_page_t page = {.unit = {.id = 1,
                                      .provider = 1,
                                      .version = 3,
                                      .abi = 1,
                                      .logical_address = WILL_CODE_BASE,
                                      .byte_size = 16,
                                      .build_id = {1}},
                             .layout = {2}};
    will_code_entry_t e[] = {{100, 1, 0, 3}, {101, 1, 2, 3}, {102, 1, 4, 3}};
    const will_code_function_t functions[] = {
        {.id = 100, .unit = 1, .symbol = "value"},
        {.id = 101, .unit = 1, .symbol = "ref"},
        {.id = 102, .unit = 1, .symbol = "paged"}};
    if (!strcmp(scenario, "paged")) {
#if defined(__linux__) && defined(__x86_64__)
        size_t n = (uintptr_t)__stop_will_offload_leaf -
                   (uintptr_t)__start_will_offload_leaf;
        assert(n && n < WILL_CODE_SIZE);
        page.unit.byte_size = n;
        memcpy(off_page, __start_will_offload_leaf, n);
        e[2].offset =
            (uintptr_t)off_leaf - (uintptr_t)__start_will_offload_leaf;
#else
        puts("host does not have x86-64 leaf fixture");
        return;
#endif
    }
    assert(SHA256(off_page, WILL_CODE_SIZE, page.unit.sha256));
    const will_code_manifest_t m = {&page, e, 1, 3};
    will_code_unit_t unit = page.unit;
    assert(SHA256(off_page, unit.byte_size, unit.sha256));
    will_code_catalog_t cat = {&unit, functions, 1, 3};
    will_dthread_binding_t bindings[] = {
        {100, 3, 1, WILL_DTHREAD_VALUE, off_echo, false, {3072, 0, 0, 1000}},
        {101, 3, 2, WILL_DTHREAD_REF, off_reference, false, {3072, 0, 0, 1000}},
        {102, 3, 1, WILL_DTHREAD_VALUE, off_symbol, true, {16384, 0, 0, 1000}}};
    will_dthread_registry_t reg[2] = {{bindings, 3, false, false},
                                      {bindings, 3, true, false}};
    const will_runtime_code_t image = {1, off_page, page.unit.byte_size};
    for (uint8_t id = 1; id <= 2; ++id) {
        will_runtime_config_t cfg = {.network = node_config(id, 1, false),
                                     .master = 1,
                                     .roster = 3,
                                     .base = 0x10000000,
                                     .page_size = 4096,
                                     .catalog = &cat,
                                     .pages = &m,
                                     .images = id == 1 ? &image : NULL,
                                     .image_count = id == 1,
                                     .offload = &reg[id - 1],
                                     .completed_v2 = off_notify};
        nodes[id].runtime = will_runtime_open(&cfg);
        assert(nodes[id].runtime);
        nodes[id].wcp = will_runtime_transport(nodes[id].runtime);
    }
    advance(600);
    will_runtime_t *r = nodes[1].runtime, *remote = nodes[2].runtime;
    sched_fake_stack_limit(will_runtime_scheduler(remote), 16384);
    assert(will_runtime_state(r) == WILL_RUNTIME_ACTIVE &&
           will_runtime_state(remote) == WILL_RUNTIME_ACTIVE);
    will_pthread_t t = {0};
    will_dthread_outcome_t out;
    assert(will_pthread_create(r, &t, 2, 1, off_echo, NULL, 0, 10) ==
           WILL_ERR_INVALID);
    assert(will_pthread_join(r, &t, &out, 10) == WILL_ERR_INVALID);
    if (!strcmp(scenario, "reference")) {
        address_result_t allocated = {0};
        assert(!will_mem_alloc(will_runtime_memory(remote), 16, &off_ref, 500,
                               node_two_done, &allocated));
        advance(150);
        assert(allocated.calls && !allocated.status);
        assert(!will_mem_write(will_runtime_memory(remote), off_ref, 0,
                               "snapshot", 8));
    } else if (!strcmp(scenario, "paged")) {
        memset(off_flash, 255, sizeof off_flash);
        assert(mmap((void *)(uintptr_t)WILL_CODE_BASE, WILL_CODE_SIZE,
                    PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
                    0) == (void *)(uintptr_t)WILL_CODE_BASE);
        will_code_backend_t backend = {.read = off_rd,
                                       .write = off_wr,
                                       .erase = off_er,
                                       .map_rx = off_map,
                                       .unmap = off_unmap,
                                       .mappings = 2};
        off_space = will_wcode_open(&m, backend);
        assert(off_space);
        const will_wcode_loader_config_t loader = {.pull = off_pull,
                                                   .ctx = remote};
        assert(!will_offload_set_space(will_runtime_offload(remote), off_space,
                                       &loader));
        off_corrupt = true;
    }
    if (!strcmp(scenario, "reboot")) {
        off_rpc_t a = {0};
        assert(!will_offload_prepare(will_runtime_offload(r), 2, 1, off_echo,
                                     NULL, 0, &a.h));
        off_send(&a, WILL_DTHREAD_CREATE);
        assert(!a.o.status);
        pthread_t w;
        assert(!pthread_create(&w, NULL, off_tick,
                               will_runtime_scheduler(remote)));
        assert(!pthread_join(w, NULL));
        advance(10);
        assert(!will_runtime_close(remote));
        will_runtime_config_t cfg = {.network = node_config(2, 2, false),
                                     .master = 1,
                                     .roster = 3,
                                     .base = 0x10000000,
                                     .page_size = 4096,
                                     .catalog = &cat,
                                     .pages = &m,
                                     .offload = &reg[1]};
        nodes[2].runtime = remote = will_runtime_open(&cfg);
        assert(remote);
        nodes[2].wcp = will_runtime_transport(remote);
        advance(800);
        assert(will_offload_send(will_runtime_offload(r), will_runtime_rpc(r),
                                 &a.h, WILL_DTHREAD_CREATE, 100, off_replied,
                                 &a) == WILL_WCP_OFFLINE);
        assert(!sched_fake_started(will_runtime_scheduler(remote)) &&
               off_calls == 1);
    } else if (!strcmp(scenario, "loss"))
        off_loss();
    else if (!strcmp(scenario, "replay") || !strcmp(scenario, "wire"))
        off_replay(!strcmp(scenario, "wire"));
    else {
        bool notice_test = !strcmp(scenario, "notify_event") || !strcmp(scenario, "notify_loss");
        bool delayed =
            !strcmp(scenario, "timeout") || !strcmp(scenario, "cancel") || notice_test;
        if (!strcmp(scenario, "notify_loss"))
            drop_forever = WILL_WCP_TASK_NOTIFY;
        if (!strcmp(scenario, "offline")) {
            isolated = 2;
            advance(1300);
        }
        pthread_t app, worker;
        assert(!pthread_create(&app, NULL, off_app, NULL));
        unsigned dispatched = 0;
        bool live = false;
        for (unsigned turns = 0; !atomic_load(&off_done); ++turns) {
            assert(turns < 30000);
            if (!strcmp(scenario, "shutdown")) {
                usleep(200);
                continue;
            }
            if (atomic_load(&off_gate)) {
                isolated = 0;
                delayed = false;
            }
            if (notice_test && turns >= 220) delayed = false;
            unsigned starts =
                sched_fake_started(will_runtime_scheduler(remote));
            if (!delayed && starts > dispatched) {
                if (live)
                    assert(!pthread_join(worker, NULL));
                if (!strcmp(scenario, "paged") && atomic_load(&off_gate))
                    off_corrupt = false;
                assert(!pthread_create(&worker, NULL, off_tick,
                                       will_runtime_scheduler(remote)));
                live = true;
                dispatched = starts;
            }
            advance(1);
            usleep(150);
        }
        assert(!pthread_join(app, NULL));
        if (live)
            assert(!pthread_join(worker, NULL));
        if (notice_test) {
            assert(off_calls == 1);
            assert(off_notified == (!strcmp(scenario, "notify_event") ? 1u : 0u));
            drop_forever = 0;
        }
        if (!strcmp(scenario, "reference")) {
            assert(will_mem_write(will_runtime_memory(r), off_ref, 0, "x", 1) !=
                   WILL_OK);
            address_result_t moved = {0};
            assert(!will_mem_acquire(will_runtime_memory(r), off_ref, 1000,
                                     node_two_done, &moved));
            advance(500);
            assert(moved.calls && !moved.status &&
                   !will_mem_write(will_runtime_memory(r), off_ref, 0, "x", 1));
        } else if (!strcmp(scenario, "paged")) {
            will_code_stats_t stats = will_wcode_stats(off_space);
            assert(stats.downloads == 1 && stats.corrupt && stats.mapping_hits);
            assert(!will_offload_set_space(will_runtime_offload(remote), NULL,
                                           NULL));
            assert(!will_wcode_close(off_space));
            assert(!munmap((void *)(uintptr_t)WILL_CODE_BASE, WILL_CODE_SIZE));
        }
    }
    assert(!will_runtime_close(r));
    assert(!will_runtime_close(remote));
    nodes[1].runtime = nodes[2].runtime = NULL;
    nodes[1].wcp = nodes[2].wcp = NULL;
}
