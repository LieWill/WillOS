#ifndef WILLOS_MAIN_CLUSTER_DEADLINES_H
#define WILLOS_MAIN_CLUSTER_DEADLINES_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t app, telemetry;
} will_cluster_deadlines_t;

static inline will_cluster_deadlines_t
will_cluster_deadlines_init(bool app, bool telemetry) {
    return (will_cluster_deadlines_t){app ? 0 : UINT64_MAX,
                                      telemetry ? 0 : UINT64_MAX};
}

static inline uint64_t
will_cluster_deadline(will_cluster_deadlines_t periodic, uint64_t runtime) {
    if (periodic.app < runtime)
        runtime = periodic.app;
    if (periodic.telemetry < runtime)
        runtime = periodic.telemetry;
    return runtime;
}

static inline bool will_cluster_due(uint64_t deadline, uint64_t now) {
    return deadline != UINT64_MAX && deadline <= now;
}

static inline uint64_t will_cluster_after(uint64_t now, uint32_t period) {
    return period > UINT64_MAX - now ? UINT64_MAX : now + period;
}

#endif
