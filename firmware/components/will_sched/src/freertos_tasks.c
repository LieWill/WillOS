#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "willos/sched/scheduler.h"
#include <stdlib.h>
#include <stdatomic.h>

struct will_sched_control {
    will_sched_t *scheduler;
    will_sched_entry_t entry;
    void *arg;
    TaskHandle_t handle;
    will_local_thread_t id;
    uint32_t result, reserved_ram, reserved_storage;
    will_local_state_t state;
    bool pause, cancel;
};

struct will_sched {
    SemaphoreHandle_t lock;
    will_local_thread_t next;
    atomic_uint completion_epoch;
    void (*wake)(void *);
    void *wake_ctx;
    will_sched_control_t threads[WILL_SCHED_MAX_TASKS];
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS &&                                 \
    CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
    uint64_t sample_us;
    configRUN_TIME_COUNTER_TYPE idle_at_sample;
    uint16_t last_load;
    bool load_valid;
#endif
};

static will_sched_control_t *find(will_sched_t *scheduler,
                                  will_local_thread_t id) {
    if (id)
        for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i)
            if (scheduler->threads[i].id == id)
                return &scheduler->threads[i];
    return NULL;
}

static will_sched_resources_t sample(will_sched_t *scheduler,
                                     uint32_t storage) {
    const uint64_t now = (uint64_t)esp_timer_get_time();
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    will_sched_resources_t result = {
        .observed_ms = now / 1000,
        .storage_free = storage,
        .free_ram = heap_caps_get_free_size(caps),
        .largest_stack = heap_caps_get_largest_free_block(caps),
        .system_tasks = uxTaskGetNumberOfTasks(),
    };
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        const will_sched_control_t *task = &scheduler->threads[i];
        if (!task->id)
            ++result.free_slots;
        if (task->handle) {
            result.free_ram -= task->reserved_ram < result.free_ram
                                   ? task->reserved_ram
                                   : result.free_ram;
            result.storage_free -= task->reserved_storage < result.storage_free
                                       ? task->reserved_storage
                                       : result.storage_free;
        }
    }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS &&                                 \
    CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
    const uint64_t elapsed = now - scheduler->sample_us;
    if (!scheduler->sample_us || elapsed >= 100000) {
        const configRUN_TIME_COUNTER_TYPE idle = ulTaskGetIdleRunTimeCounter();
        if (scheduler->sample_us &&
            elapsed <= UINT32_MAX / CONFIG_FREERTOS_NUMBER_OF_CORES) {
            const uint64_t capacity = elapsed * CONFIG_FREERTOS_NUMBER_OF_CORES;
            const configRUN_TIME_COUNTER_TYPE delta =
                idle - scheduler->idle_at_sample;
            scheduler->last_load =
                delta >= capacity ? 0
                                  : 1000 - (delta * UINT64_C(1000)) / capacity;
            scheduler->load_valid = true;
        } else {
            scheduler->load_valid = false;
        }
        scheduler->idle_at_sample = idle;
        scheduler->sample_us = now;
    }
    result.load_permille = scheduler->last_load;
    result.load_valid = scheduler->load_valid;
#endif
    return result;
}

will_sched_t *will_sched_create(void) {
    will_sched_t *scheduler = calloc(1, sizeof(*scheduler));
    if (!scheduler)
        return NULL;
    atomic_init(&scheduler->completion_epoch, 0);
    scheduler->lock = xSemaphoreCreateMutex();
    if (!scheduler->lock) {
        free(scheduler);
        return NULL;
    }
    return scheduler;
}

void will_sched_set_wake(will_sched_t *s, void (*wake)(void *), void *ctx) {
    if (!s) return;
    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->wake = wake;
    s->wake_ctx = ctx;
    xSemaphoreGive(s->lock);
}
uint32_t will_sched_completion_epoch(const will_sched_t *s) {
    return s ? atomic_load(&s->completion_epoch) : 0;
}

will_status_t will_sched_destroy(will_sched_t *scheduler) {
    if (!scheduler)
        return WILL_ERR_INVALID;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    for (size_t i = 0; i < WILL_SCHED_MAX_TASKS; ++i) {
        if (scheduler->threads[i].handle) {
            xSemaphoreGive(scheduler->lock);
            return WILL_ERR_BUSY;
        }
    }
    xSemaphoreGive(scheduler->lock);
    vSemaphoreDelete(scheduler->lock);
    free(scheduler);
    return WILL_OK;
}

will_status_t will_sched_sample(will_sched_t *scheduler, uint32_t storage,
                                will_sched_resources_t *out) {
    if (!scheduler || !out)
        return WILL_ERR_INVALID;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    *out = sample(scheduler, storage);
    xSemaphoreGive(scheduler->lock);
    return WILL_OK;
}

bool will_sched_checkpoint(will_sched_control_t *control) {
    if (!control || xTaskGetCurrentTaskHandle() != control->handle)
        return false;
    will_sched_t *scheduler = control->scheduler;
    for (;;) {
        xSemaphoreTake(scheduler->lock, portMAX_DELAY);
        bool cancel = control->cancel, pause = control->pause;
        control->state =
            pause && !cancel ? WILL_THREAD_PAUSED : WILL_THREAD_RUNNING;
        xSemaphoreGive(scheduler->lock);
        if (cancel || !pause)
            return !cancel;
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

static void run(void *ctx) {
    if (!esp_ptr_internal(&ctx))
        abort();
    will_sched_control_t *control = ctx;
    will_sched_t *scheduler = control->scheduler;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    xSemaphoreGive(scheduler->lock);
    const uint32_t result = will_sched_checkpoint(control)
                                ? control->entry(control, control->arg)
                                : 0;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    control->result = result;
    control->state =
        control->cancel ? WILL_THREAD_CANCELLED : WILL_THREAD_COMPLETE;
    control->handle = NULL;
    atomic_fetch_add(&scheduler->completion_epoch, 1);
    if (scheduler->wake) scheduler->wake(scheduler->wake_ctx);
    xSemaphoreGive(scheduler->lock);
    vTaskDelete(NULL);
}

will_status_t will_sched_spawn(will_sched_t *scheduler,
                               const will_sched_requirements_t *need,
                               uint32_t storage, unsigned priority,
                               will_sched_entry_t entry, void *arg,
                               will_local_thread_t *out) {
    if (!scheduler || !need || !entry || !out ||
        priority >= configMAX_PRIORITIES)
        return WILL_ERR_INVALID;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    will_sched_resources_t have = sample(scheduler, storage);
    will_status_t status = will_sched_admit(&have, need, have.observed_ms, 0);
    if (status == WILL_OK && scheduler->next == UINT32_MAX)
        status = WILL_ERR_NO_SPACE;
    if (status == WILL_OK) {
        size_t i = 0;
        while (scheduler->threads[i].id)
            ++i;
        will_sched_control_t *control = &scheduler->threads[i];
        *control =
            (will_sched_control_t){.scheduler = scheduler,
                                   .entry = entry,
                                   .arg = arg,
                                   .reserved_ram = need->extra_ram,
                                   .reserved_storage = need->storage_bytes,
                                   .id = ++scheduler->next,
                                   .state = WILL_THREAD_RUNNING};
        if (xTaskCreate(run, "will_thread", need->stack_bytes, control,
                        priority, &control->handle) != pdPASS) {
            *control = (will_sched_control_t){0};
            status = WILL_ERR_NO_SPACE;
        } else {
            *out = control->id;
        }
    }
    xSemaphoreGive(scheduler->lock);
    return status;
}

will_status_t will_sched_query(will_sched_t *scheduler, will_local_thread_t id,
                               will_local_state_t *state, uint32_t *result) {
    if (!scheduler || !state)
        return WILL_ERR_INVALID;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    const will_sched_control_t *control = find(scheduler, id);
    if (control) {
        *state = control->state;
        if (result && !control->handle)
            *result = control->result;
    }
    xSemaphoreGive(scheduler->lock);
    return control ? WILL_OK : WILL_ERR_NOT_FOUND;
}

typedef enum { PAUSE, RESUME, CANCEL, REAP } task_action_t;

static will_status_t update(will_sched_t *scheduler, will_local_thread_t id,
                            task_action_t action) {
    if (!scheduler)
        return WILL_ERR_INVALID;
    xSemaphoreTake(scheduler->lock, portMAX_DELAY);
    will_sched_control_t *control = find(scheduler, id);
    will_status_t status = WILL_OK;
    if (!control) {
        status = WILL_ERR_NOT_FOUND;
    } else if (action == REAP) {
        if (control->handle)
            status = WILL_ERR_BUSY;
        else
            *control = (will_sched_control_t){0};
    } else if (!control->handle) {
        status = control->state == WILL_THREAD_CANCELLED && action == CANCEL
                     ? WILL_OK
                     : WILL_ERR_REJECTED;
    } else {
        if (action == CANCEL)
            control->cancel = true;
        control->pause = action == PAUSE;
        if (!control->pause)
            xTaskNotifyGive(control->handle);
    }
    xSemaphoreGive(scheduler->lock);
    return status;
}

will_status_t will_sched_pause(will_sched_t *scheduler,
                               will_local_thread_t id) {
    return update(scheduler, id, PAUSE);
}
will_status_t will_sched_resume(will_sched_t *scheduler,
                                will_local_thread_t id) {
    return update(scheduler, id, RESUME);
}
will_status_t will_sched_cancel(will_sched_t *scheduler,
                                will_local_thread_t id) {
    return update(scheduler, id, CANCEL);
}
will_status_t will_sched_reap(will_sched_t *scheduler, will_local_thread_t id) {
    return update(scheduler, id, REAP);
}
