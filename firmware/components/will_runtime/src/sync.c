#include "willos/runtime/sync.h"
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
    atomic_bool abandoned;
    will_dsync_request_t request;
    will_dsync_result_t result;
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
static exchange_t *make_exchange(void) {
    exchange_t *x = calloc(1, sizeof(*x));
    if (!x)
        return NULL;
    atomic_init(&x->refs, 1);
    atomic_init(&x->abandoned, false);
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
/* Exactly one owner-held reference is transferred into an accepted callback;
 * detach releases it only when the adapter guarantees that callback cannot run.
 * The separate detach action has its own reference, so late completion cannot
 * free the heap exchange before the detach action executes. */
static void response(void *ctx, const will_dsync_result_t *result) {
    exchange_t *x = ctx;
    if (result) x->result = *result;
    done(x, WILL_OK);
}

static void start(will_runtime_t *r, void *ctx) {
    exchange_t *x = ctx;
    if (!r || atomic_load(&x->abandoned)) {
        done(x, WILL_ERR_CANCELLED);
        return;
    }
    will_dsync_t *ds = will_runtime_sync(r);
    if (!ds) {
        done(x, WILL_ERR_UNSUPPORTED);
        return;
    }
    uint32_t remaining = left(x->deadline);
    if (!remaining) {
        done(x, WILL_ERR_TIMEOUT);
        return;
    }
    if (!will_dsync_submit_for(ds, &x->request, remaining, response, x))
        done(x, WILL_ERR_BUSY);
}
static void abandon(will_runtime_t *r, void *ctx) {
    exchange_t *x = ctx;
    will_dsync_t *ds = r ? will_runtime_sync(r) : NULL;
    if (ds && will_dsync_detach(ds, x))
        drop(x);
    drop(x);
}

will_status_t will_sync_call(will_runtime_t *r, const will_dsync_request_t *request,
                             uint32_t timeout_ms, will_dsync_result_t *out) {
    if (!out) return WILL_ERR_INVALID;
    *out = (will_dsync_result_t){.status = WILL_DSYNC_UNKNOWN};
    if (!request || !timeout_ms || !will_runtime_application_task(r))
        return WILL_ERR_INVALID;
    out->ref = request->ref; out->lane = request->lane; out->seq = request->seq;
    exchange_t *x = make_exchange();
    if (!x) return WILL_ERR_NO_SPACE;
    x->request = *request;
    x->result = *out;
    x->deadline = clock_ms() + timeout_ms;
    atomic_fetch_add(&x->refs, 1);
    will_status_t rc = will_runtime_post(r, start, x);
    if (rc != WILL_OK) {
        drop(x); /* not posted */
    } else if (wait_for(x)) {
        *out = x->result;
        rc = x->rc;
    } else {
        atomic_store(&x->abandoned, true);
        atomic_fetch_add(&x->refs, 1);
        if (will_runtime_post(r, abandon, x) != WILL_OK)
            /* Callback remains safe and bounded by its original absolute expiry or
             * close; caller may query after its original slot retires. */
            drop(x);
        rc = WILL_ERR_TIMEOUT;
    }
    drop(x);
    return rc;
}
