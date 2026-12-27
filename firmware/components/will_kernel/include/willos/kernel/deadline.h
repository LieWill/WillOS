#ifndef WILLOS_KERNEL_DEADLINE_H
#define WILLOS_KERNEL_DEADLINE_H

#include <stdint.h>

/* One scheduler tick expressed on an integer-millisecond clock. */
static inline uint32_t will_kernel_tick_period_ms(uint32_t ticks_per_second) {
    return ticks_per_second && ticks_per_second <= 1000
               ? 1000 / ticks_per_second
               : 1;
}

/* Convert an absolute monotonic deadline to ceiling-rounded scheduler ticks.
 * UINT64_MAX denotes no deadline. Finite results saturate at UINT32_MAX. */
static inline uint32_t will_kernel_wait_ticks(uint64_t now_ms,
    uint64_t deadline_ms, uint32_t ticks_per_second) {
    if (!ticks_per_second)
        return 0;
    if (deadline_ms == UINT64_MAX)
        return UINT32_MAX;
    if (deadline_ms <= now_ms)
        return 0;
    uint64_t ms = deadline_ms - now_ms;
    uint64_t seconds = ms / 1000;
    if (seconds > UINT32_MAX / ticks_per_second)
        return UINT32_MAX;
    uint64_t ticks = seconds * ticks_per_second +
                     ((ms % 1000) * ticks_per_second + 999) / 1000;
    return ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks;
}

#endif
