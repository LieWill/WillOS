#include "sched_fake.h"
#include <stdatomic.h>
#include <stdlib.h>

struct will_sched_control {
    atomic_bool cancelled;
};
struct will_sched {
    will_sched_entry_t entry;
    void *ctx;
    will_local_thread_t id, next;
    _Atomic(will_local_state_t) state;
    uint32_t result;
    unsigned starts, stack_limit;
    atomic_uint completion_epoch;
    void (*wake)(void *);
    void *wake_ctx;
    bool finish_after_query;
    will_sched_control_t control;
};

will_sched_t *will_sched_create(void) {
    will_sched_t *s = calloc(1, sizeof(*s));
    if (s) atomic_init(&s->completion_epoch, 0);
    return s;
}

void will_sched_set_wake(will_sched_t *s, void (*wake)(void *), void *ctx) {
    s->wake = wake;
    s->wake_ctx = ctx;
}
uint32_t will_sched_completion_epoch(const will_sched_t *s) {
    return s ? atomic_load(&s->completion_epoch) : 0;
}
will_status_t will_sched_destroy(will_sched_t *scheduler) {
    free(scheduler);
    return WILL_OK;
}

void sched_fake_finish_after_query(will_sched_t *s) {
    s->finish_after_query = true;
}

void sched_fake_tick(will_sched_t *s) {
    if (s && s->id && s->state == WILL_THREAD_RUNNING) {
        if (!s->control.cancelled)
            s->result = s->entry(&s->control, s->ctx);
        s->state =
            s->control.cancelled ? WILL_THREAD_CANCELLED : WILL_THREAD_COMPLETE;
        atomic_fetch_add(&s->completion_epoch, 1);
        if (s->wake) s->wake(s->wake_ctx);
    }
}

void sched_fake_stack_limit(will_sched_t *s, unsigned bytes) {
    s->stack_limit = bytes;
}

unsigned sched_fake_started(const will_sched_t *s) { return s->starts; }

will_status_t will_sched_sample(will_sched_t *s, uint32_t storage,
                                will_sched_resources_t *out) {
    *out = (will_sched_resources_t){
        .free_ram = s->stack_limit ? 2 * s->stack_limit : 8192,
        .largest_stack = s->stack_limit ? s->stack_limit : 4096,
        .storage_free = storage,
        .free_slots = !s->id,
        .load_valid = true,
        .load_permille = 300,
    };
    return WILL_OK;
}

will_status_t will_sched_spawn(will_sched_t *s,
                               const will_sched_requirements_t *need,
                               uint32_t storage, unsigned priority,
                               will_sched_entry_t entry, void *ctx,
                               will_local_thread_t *out) {
    (void)priority;
    will_sched_resources_t have;
    will_sched_sample(s, storage, &have);
    will_status_t status = will_sched_admit(&have, need, 0, 0);
    if (status != WILL_OK)
        return status;
    s->entry = entry;
    s->ctx = ctx;
    s->control = (will_sched_control_t){0};
    s->id = ++s->next;
    s->state = WILL_THREAD_RUNNING;
    ++s->starts;
    *out = s->id;
    return WILL_OK;
}

will_status_t will_sched_query(will_sched_t *s, will_local_thread_t id,
                               will_local_state_t *state, uint32_t *result) {
    if (s->id != id || !id)
        return WILL_ERR_NOT_FOUND;
    *state = s->state;
    *result =
        (*state == WILL_THREAD_COMPLETE || *state == WILL_THREAD_CANCELLED)
            ? s->result
            : 0;
    /* Model a worker finishing just after the scheduler unlocks. */
    if (s->finish_after_query) {
        s->finish_after_query = false;
        sched_fake_tick(s);
    }
    return WILL_OK;
}

will_status_t will_sched_cancel(will_sched_t *s, will_local_thread_t id) {
    if (s->id != id || !id)
        return WILL_ERR_NOT_FOUND;
    if (s->state == WILL_THREAD_COMPLETE)
        return WILL_ERR_REJECTED;
    s->control.cancelled = true;
    return WILL_OK;
}

will_status_t will_sched_reap(will_sched_t *s, will_local_thread_t id) {
    if (s->id != id || !id)
        return WILL_ERR_NOT_FOUND;
    if (s->state == WILL_THREAD_RUNNING)
        return WILL_ERR_BUSY;
    s->id = 0;
    s->result = 0;
    return WILL_OK;
}

bool will_sched_checkpoint(will_sched_control_t *control) {
    return !control->cancelled;
}
