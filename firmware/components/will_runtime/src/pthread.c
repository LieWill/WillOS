#include "willos/runtime/pthread.h"
#include "willos/runtime/transport.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#endif

/* An app timeout must not leave a pointer to an application stack frame,
 * its result slot, or semaphore inside an owner action/in-flight RPC. */
typedef struct {
    atomic_uint refs;
#ifdef ESP_PLATFORM
    SemaphoreHandle_t signal;
#else
    pthread_cond_t cv;
    pthread_mutex_t lock;
    bool ready;
#endif
    uint64_t deadline;
    unsigned op;
    will_dthread_start_t key; /* local only: owner prepare action */
    will_dthread_handle_t h;
    will_dthread_outcome_t result;
    will_status_t rc;
} exchange_t;

static uint64_t clock_ms(void) {
#ifdef ESP_PLATFORM
    return (uint64_t)esp_timer_get_time() / 1000;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}
static uint32_t left(uint64_t deadline) {
    uint64_t t = clock_ms();
    return t >= deadline ? 0 : (uint32_t)(deadline - t);
}
static void pause_ms(uint64_t deadline, unsigned cap) {
    unsigned ms = left(deadline);
    if (!ms)
        return;
    if (ms > cap)
        ms = cap;
#ifdef ESP_PLATFORM
    vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
#else
    struct timespec t = {0, (long)ms * 1000000};
    nanosleep(&t, NULL);
#endif
}

static exchange_t *make_exchange(void) {
    exchange_t *x = calloc(1, sizeof(*x));
    if (!x)
        return NULL;
    atomic_init(&x->refs, 1);
#ifdef ESP_PLATFORM
    x->signal = xSemaphoreCreateBinary();
    if (!x->signal) {
        free(x);
        return NULL;
    }
#else
    if (pthread_mutex_init(&x->lock, NULL)) {
        free(x);
        return NULL;
    }
    pthread_condattr_t a;
    if (pthread_condattr_init(&a))
        goto fail_lock;
    int rc = pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    if (!rc)
        rc = pthread_cond_init(&x->cv, &a);
    pthread_condattr_destroy(&a);
    if (rc) {
    fail_lock:
        pthread_mutex_destroy(&x->lock);
        free(x);
        return NULL;
    }
#endif
    return x;
}
static void drop(exchange_t *x) {
    if (atomic_fetch_sub(&x->refs, 1) != 1)
        return;
#ifdef ESP_PLATFORM
    vSemaphoreDelete(x->signal);
#else
    pthread_cond_destroy(&x->cv);
    pthread_mutex_destroy(&x->lock);
#endif
    free(x);
}
static void done(exchange_t *x, will_status_t rc) {
    x->rc = rc;
#ifdef ESP_PLATFORM
    xSemaphoreGive(x->signal);
#else
    pthread_mutex_lock(&x->lock);
    x->ready = true;
    pthread_cond_signal(&x->cv);
    pthread_mutex_unlock(&x->lock);
#endif
    drop(x);
}
static bool wait_for(exchange_t *x) {
#ifdef ESP_PLATFORM
    uint32_t ms = left(x->deadline);
    /* Slice long waits: pdMS_TO_TICKS may wrap for a large user budget. */
    do {
        uint32_t slice = ms > 1000 ? 1000 : ms;
        TickType_t ticks = pdMS_TO_TICKS(slice);
        if (xSemaphoreTake(x->signal, ms && !ticks ? 1 : ticks) == pdTRUE)
            return true;
        ms = left(x->deadline);
    } while (ms);
    return false;
#else
    struct timespec deadline = {(time_t)(x->deadline / 1000),
                                (long)(x->deadline % 1000) * 1000000};
    pthread_mutex_lock(&x->lock);
    int rc = 0;
    while (!x->ready && !rc)
        rc = pthread_cond_timedwait(&x->cv, &x->lock, &deadline);
    bool ok = x->ready;
    pthread_mutex_unlock(&x->lock);
    return ok;
#endif
}
static void replied(will_wcp_rpc_result_t status, const uint8_t *b, size_t n,
                    void *ctx) {
    exchange_t *x = ctx;
    if (status != WILL_WCP_RPC_OK) {
        done(x, status == WILL_WCP_RPC_TIMEOUT  ? WILL_ERR_TIMEOUT
                : status == WILL_WCP_RPC_LINK   ? WILL_ERR_OFFLINE
                : status == WILL_WCP_RPC_DENIED ? WILL_ERR_REJECTED
                                                : WILL_ERR_IO);
        return;
    }
    done(x, will_dthread_decode_outcome(&x->h, b, n, &x->result)
                ? x->result.status
                : WILL_ERR_IO);
}
enum { WAIT_NOTICE = 0x100, NOTICE_FALLBACK_MS = 100 };
static void notice_done(will_status_t rc, void *ctx) { done(ctx, rc); }

static void submit(will_runtime_t *r, void *ctx) {
    exchange_t *x = ctx;
    uint32_t budget = left(x->deadline);
    if (!r || !budget) {
        done(x, r ? WILL_ERR_TIMEOUT : WILL_ERR_OFFLINE);
        return;
    }
    will_offload_t *s = will_runtime_offload(r);
    if (!s) {
        done(x, WILL_ERR_UNSUPPORTED);
        return;
    }
    if (!x->op) {
        /* prepare copies the bytes before assigning the output handle. */
        done(x, will_offload_prepare(s, x->h.worker, x->h.worker_epoch, x->key,
                                     x->h.args.bytes, x->h.args.count, &x->h));
        return;
    }
    if (!will_member_bit(x->h.worker)) {
        done(x, WILL_ERR_INVALID);
        return;
    }
    const will_member_view_t *view = will_runtime_members(r);
    if (view && view->epoch[x->h.worker] &&
        view->epoch[x->h.worker] != x->h.worker_epoch) {
        done(x, WILL_ERR_STALE);
        return;
    }
    if (will_wcp_epoch(will_runtime_transport(r)) != x->h.caller_epoch) {
        done(x, WILL_ERR_STALE);
        return;
    }
    if (x->op == WAIT_NOTICE) {
        will_status_t rc = will_offload_wait_notice(s, &x->h, budget, notice_done, x);
        if (rc != WILL_OK) done(x, rc);
        return;
    }
    will_wcp_status_t rc = will_offload_send(s, will_runtime_rpc(r), &x->h,
                                             x->op, budget, replied, x);
    if (rc != WILL_WCP_OK)
        done(x, rc == WILL_WCP_OFFLINE ? WILL_ERR_OFFLINE
                : rc == WILL_WCP_BUSY  ? WILL_ERR_BUSY
                                       : WILL_ERR_INVALID);
}
static will_status_t attempt(will_runtime_t *r, will_dthread_handle_t *h,
                             unsigned op, will_dthread_start_t fn,
                             uint64_t deadline, will_dthread_outcome_t *out) {
    exchange_t *x = make_exchange();
    if (!x)
        return WILL_ERR_NO_SPACE;
    x->op = op;
    x->key = fn;
    x->h = *h;
    x->deadline = deadline;
    atomic_fetch_add(&x->refs, 1); /* posted owner or RPC callback */
    will_status_t rc = will_runtime_post(r, submit, x);
    if (rc != WILL_OK)
        drop(x);
    else if (!wait_for(x))
        rc = WILL_ERR_TIMEOUT;
    else {
        rc = x->rc;
        if (!op && rc == WILL_OK)
            *h = x->h;
        if (out)
            *out = x->result;
    }
    drop(x);
    return rc;
}
static bool retryable(will_status_t rc) {
    return rc == WILL_ERR_BUSY || rc == WILL_ERR_OFFLINE ||
           rc == WILL_ERR_TIMEOUT;
}
static will_status_t until(will_runtime_t *r, will_dthread_handle_t *h,
                           unsigned op, will_dthread_start_t fn,
                           uint64_t deadline, will_dthread_outcome_t *out) {
    while (left(deadline)) {
        will_status_t rc = attempt(r, h, op, fn, deadline, out);
        if (!retryable(rc))
            return rc;
        pause_ms(deadline, 10);
    }
    return WILL_ERR_TIMEOUT;
}
/* The authenticated notification only shortens the wait. Its payload is not
 * the join result. A lost notice always falls back to a bounded REAP, and
 * the final short slice reserves time for an authoritative RPC. */
static will_status_t reap_when_ready(will_runtime_t *r, will_dthread_handle_t *h,
                                     uint64_t deadline, will_dthread_outcome_t *out) {
    bool hinted = false;
    while (left(deadline)) {
        unsigned remaining = left(deadline);
        unsigned slice = remaining > 2 * NOTICE_FALLBACK_MS ? NOTICE_FALLBACK_MS
                                                            : remaining / 2;
        if (slice && !hinted) {
            uint64_t until_notice = clock_ms() + slice;
            if (until_notice > deadline) until_notice = deadline;
            will_status_t n = attempt(r, h, WAIT_NOTICE, NULL, until_notice, NULL);
            if (n == WILL_OK) hinted = true;
            else if (n == WILL_ERR_STALE || n == WILL_ERR_CANCELLED) return n;
            else pause_ms(until_notice, slice); /* missing/evicted hint: slow fallback */
        }
        if (!left(deadline)) break;
        will_status_t rc = attempt(r, h, WILL_DTHREAD_REAP, NULL, deadline, out);
        if (!retryable(rc)) return rc;
        if (hinted) pause_ms(deadline, NOTICE_FALLBACK_MS);
    }
    return WILL_ERR_TIMEOUT;
}

/* No application stack/handle is retained by cleanup. Queue one bounded
 * attempt; a caller requiring confirmation can retry idempotent release. */
typedef struct { will_dthread_handle_t h; uint64_t deadline; } forget_t;
static void forget_done(will_wcp_rpc_result_t rc, const uint8_t *b, size_t n, void *ctx) {
    (void)rc; (void)b; (void)n; (void)ctx;
}
static void submit_forget(will_runtime_t *r, void *ctx) {
    forget_t *f = ctx;
    uint32_t budget = left(f->deadline);
    if (r && budget) {
        will_offload_t *s = will_runtime_offload(r);
        if (s) (void)will_offload_send(s, will_runtime_rpc(r), &f->h,
                         WILL_DTHREAD_FORGET, budget, forget_done, NULL);
    }
    free(f);
}
static void forget_later(will_runtime_t *r, const will_dthread_handle_t *h,
                         uint64_t deadline) {
    if (!left(deadline)) return;
    forget_t *f = malloc(sizeof(*f));
    if (!f) return;
    *f = (forget_t){.h = *h, .deadline = deadline};
    if (will_runtime_post(r, submit_forget, f) != WILL_OK) free(f);
}

will_status_t will_pthread_create(will_runtime_t *r, will_pthread_t *t,
                                  uint8_t worker, will_epoch_t epoch,
                                  will_dthread_start_t fn, const void *args,
                                  size_t n, uint32_t timeout) {
    if (!will_runtime_application_task(r) || !t || t->handle.request ||
        !timeout || !fn || !will_member_bit(worker) ||
        n > WILL_DTHREAD_ARGS_MAX || (n && !args))
        return WILL_ERR_INVALID;
    uint64_t deadline = clock_ms() + timeout;
    will_dthread_handle_t h = {
        .worker = worker, .worker_epoch = epoch, .args = {.count = n}};
    if (n)
        memcpy(h.args.bytes, args, n);
    will_status_t rc = until(r, &h, 0, fn, deadline, NULL);
    if (rc)
        return rc; /* a delayed prepare can never submit a CREATE */
    *t = (will_pthread_t){.handle = h};
    will_dthread_outcome_t result = {0};
    rc = until(r, &t->handle, WILL_DTHREAD_CREATE, NULL, deadline, &result);
    if (rc == WILL_OK) {
        t->accepted = true;
        if (result.terminal != WILL_DTHREAD_PENDING) {
            t->saved = result;
            t->terminal_cached = true;
        }
    }
    return rc;
}
will_status_t will_pthread_join(will_runtime_t *r, will_pthread_t *t,
                                will_dthread_outcome_t *out, uint32_t timeout) {
    if (!will_runtime_application_task(r) || !t || !out || !t->handle.request ||
        !timeout)
        return WILL_ERR_INVALID;
    if (t->joined) {
        *out = t->saved;
        return WILL_OK;
    }
    uint64_t deadline = clock_ms() + timeout;
    will_dthread_outcome_t result = {0};
    will_status_t rc = WILL_ERR_TIMEOUT;
    if (t->terminal_cached) result = t->saved;
    else {
        if (!t->accepted) {
            rc = until(r, &t->handle, WILL_DTHREAD_CREATE, NULL, deadline, &result);
            if (rc) goto unknown;
            t->accepted = true;
        }
        if (result.terminal == WILL_DTHREAD_PENDING) {
            rc = reap_when_ready(r, &t->handle, deadline, &result);
            if (rc) goto unknown;
        }
    }
    if (result.terminal == WILL_DTHREAD_PENDING) {
        rc = WILL_ERR_IO;
        goto unknown;
    }
    t->saved = result;
    t->joined = true;
    *out = result;
    forget_later(r, &t->handle, deadline);
    return WILL_OK;
unknown:
    *out = (will_dthread_outcome_t){.terminal = WILL_DTHREAD_UNKNOWN,
                                    .status = rc};
    return rc;
}
will_status_t will_pthread_cancel(will_runtime_t *r, will_pthread_t *t,
                                  uint32_t timeout) {
    if (!will_runtime_application_task(r) || !t || !t->handle.request ||
        !timeout)
        return WILL_ERR_INVALID;
    if (t->joined)
        return WILL_ERR_REJECTED;
    return until(r, &t->handle, WILL_DTHREAD_CANCEL, NULL, clock_ms() + timeout,
                 NULL);
}
will_status_t will_pthread_release(will_runtime_t *r, will_pthread_t *t,
                                   uint32_t timeout) {
    if (!will_runtime_application_task(r) || !t || !t->joined || !timeout)
        return WILL_ERR_INVALID;
    if (t->released)
        return WILL_OK;
    will_status_t rc = until(r, &t->handle, WILL_DTHREAD_FORGET, NULL,
                             clock_ms() + timeout, NULL);
    if (rc == WILL_OK)
        t->released = true;
    return rc;
}
