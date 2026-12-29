#pragma once
#include "willos/common/types.h"
#include <string.h>

enum { SPAN_FIELDS = 8, SPAN_LIMIT = 4096 };
typedef struct {
    uint16_t count, packed;
    struct { uint16_t start, length; } part[SPAN_FIELDS];
} span_plan_t;

static inline bool span_plan(const will_range_t *r, unsigned count, uint32_t capacity,
                             will_range_t *span, span_plan_t *plan) {
    if (!r || !count || count > SPAN_FIELDS)
        return false;
    uint32_t lo = UINT32_MAX, hi = 0, total = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!will_range_valid(r[i], UINT32_MAX) || r[i].length > SPAN_LIMIT - total)
            return false;
        total += r[i].length;
        if (r[i].offset < lo) lo = r[i].offset;
        if (r[i].offset + r[i].length > hi) hi = r[i].offset + r[i].length;
    }
    if (hi - lo > SPAN_LIMIT || total > capacity)
        return false;
    *span = (will_range_t){lo, hi - lo};
    plan->count = count;
    plan->packed = total;
    for (unsigned i = 0; i < count; ++i) {
        plan->part[i].start = r[i].offset - lo;
        plan->part[i].length = r[i].length;
    }
    return true;
}

static inline void span_copy(const span_plan_t *plan, void *out, const uint8_t *src) {
    uint8_t *p = out;
    for (unsigned i = 0; i < plan->count; ++i) {
        memcpy(p, src + plan->part[i].start, plan->part[i].length);
        p += plan->part[i].length;
    }
}
