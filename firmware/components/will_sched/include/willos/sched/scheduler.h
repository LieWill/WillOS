#ifndef WILLOS_SCHED_SCHEDULER_H
#define WILLOS_SCHED_SCHEDULER_H

#include "willos/common/status.h"
#include "willos/common/types.h"

enum { WILL_SCHED_MAX_TASKS = 8, WILL_SCHED_MIN_STACK = 2048 };
typedef struct will_sched will_sched_t;
typedef struct will_sched_control will_sched_control_t;
typedef uint32_t will_local_thread_t;

typedef enum {
    WILL_THREAD_RUNNING,
    WILL_THREAD_PAUSED,
    WILL_THREAD_COMPLETE,
    WILL_THREAD_CANCELLED,
} will_local_state_t;

typedef struct {
    uint64_t observed_ms;
    uint32_t free_ram, largest_stack, storage_free, system_tasks;
    uint16_t load_permille;
    uint8_t free_slots;
    bool load_valid;
} will_sched_resources_t;

typedef struct {
    uint32_t stack_bytes, extra_ram, storage_bytes;
    uint16_t max_load_permille;
} will_sched_requirements_t;

typedef struct {
    will_node_id_t id;
    bool online;
    will_sched_resources_t resources;
} will_sched_candidate_t;

/* Resources are stamped in the observer's monotonic clock domain.
 * Unknown CPU load is eligible for a 1000-permille limit. */
will_status_t will_sched_admit(const will_sched_resources_t *,
                               const will_sched_requirements_t *,
                               uint64_t now_ms, uint64_t max_age_ms);
will_status_t will_sched_choose(const will_sched_candidate_t *, unsigned count,
                                const will_sched_requirements_t *,
                                uint64_t now_ms, uint64_t max_age_ms,
                                will_node_id_t *out);

/* Optional cost hints only among resource-admissible candidates. Caller
 * supplies current authenticated boot/view epochs (indexed as candidates)
 * and comparable estimates of execution cost, including data movement and
 * warm/cold code installation. Missing or stale cost for any eligible node
 * falls back to the existing deterministic resource-only choice. */
typedef struct {
    will_node_id_t id;
    uint64_t epoch, observed_ms;
    uint32_t view;
    uint64_t compute_us, movement_us, code_us;
} will_sched_locality_hint_t;
will_status_t will_sched_choose_locality(const will_sched_candidate_t *, unsigned count,
    const will_sched_requirements_t *, uint64_t now_ms, uint64_t max_age_ms,
    const uint64_t *epochs, uint32_t view, const will_sched_locality_hint_t *hints,
    unsigned hint_count, will_node_id_t *out);

/* ESP-IDF adapter. All APIs run in task context. Resource sampling and
 * task APIs serialize on a mutex. Creation and destruction require an
 * exclusive owner. A borrowed thread argument stays valid until terminal
 * status. Pause and cancel take effect at the next checkpoint. */
will_sched_t *will_sched_create(void);
/* Register before spawning. Wake must be nonblocking and must not query
 * the scheduler: it follows terminal publication under the scheduler lock.
 * The epoch permits services to bypass only their periodic completion gate. */
void will_sched_set_wake(will_sched_t *, void (*wake)(void *), void *ctx);
uint32_t will_sched_completion_epoch(const will_sched_t *);
will_status_t will_sched_destroy(will_sched_t *);
will_status_t will_sched_sample(will_sched_t *, uint32_t service_storage_free,
                                will_sched_resources_t *out);
typedef uint32_t (*will_sched_entry_t)(will_sched_control_t *, void *);
will_status_t will_sched_spawn(will_sched_t *,
                               const will_sched_requirements_t *,
                               uint32_t storage_free, unsigned priority,
                               will_sched_entry_t, void *,
                               will_local_thread_t *out);
will_status_t will_sched_query(will_sched_t *, will_local_thread_t,
                               will_local_state_t *, uint32_t *result);
will_status_t will_sched_pause(will_sched_t *, will_local_thread_t);
will_status_t will_sched_resume(will_sched_t *, will_local_thread_t);
will_status_t will_sched_cancel(will_sched_t *, will_local_thread_t);
will_status_t will_sched_reap(will_sched_t *, will_local_thread_t);
/* The worker may use this in a loop. It can block while paused and returns
 * false when cancelled. The thread owns its default FreeRTOS notification. */
bool will_sched_checkpoint(will_sched_control_t *);

#endif
