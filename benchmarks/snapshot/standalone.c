#include "span.h"
#include <assert.h>
#include <stdio.h>

static uint32_t state = 0x12345678u;
static uint32_t rnd(void) { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; }
static bool reference(const will_range_t *r, unsigned n, uint32_t cap) {
    if (!r || !n || n > SPAN_FIELDS) return false;
    uint64_t lo = UINT32_MAX, hi = 0, total = 0;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t end = (uint64_t)r[i].offset + r[i].length;
        if (!r[i].length || end > UINT32_MAX) return false;
        if (r[i].offset < lo) lo = r[i].offset;
        if (end > hi) hi = end;
        total += r[i].length;
    }
    return total <= SPAN_LIMIT && hi - lo <= SPAN_LIMIT && total <= cap;
}
static void check(const will_range_t *r, unsigned n, uint32_t cap) {
    will_range_t span = {0, 0}; span_plan_t plan = {0};
    bool ok = span_plan(r, n, cap, &span, &plan);
    assert(ok == reference(r, n, cap));
    if (!ok) return;
    uint8_t src[SPAN_LIMIT], actual[SPAN_LIMIT], expected[SPAN_LIMIT];
    for (unsigned i = 0; i < SPAN_LIMIT; ++i) src[i] = (uint8_t)rnd();
    unsigned used = 0;
    for (unsigned i = 0; i < n; ++i) {
        assert(r[i].offset >= span.offset);
        assert((uint64_t)r[i].offset + r[i].length <= (uint64_t)span.offset + span.length);
        memcpy(expected + used, src + (r[i].offset - span.offset), r[i].length);
        used += r[i].length;
    }
    assert(plan.count == n && plan.packed == used);
    span_copy(&plan, actual, src);
    assert(memcmp(actual, expected, used) == 0);
}
int main(void) {
    will_range_t a[] = {{32,4},{0,4},{16,4}};
    will_range_t s; span_plan_t p;
    check(a, 3, 12);
    assert(span_plan(a, 3, 12, &s, &p));
    assert(p.packed == 12 && s.offset == 0 && s.length == 36);
    printf("three fields: useful=%u bytes, span=%u bytes\n", p.packed, s.length);
    will_range_t overlap[] = {{10,8},{12,8},{10,8}}; check(overlap, 3, 24);
    will_range_t gap[] = {{0,1},{4095,1}}; check(gap, 2, 2);
    will_range_t wide[] = {{0,1},{4096,1}}; check(wide, 2, 2);
    will_range_t full[] = {{0,4096}}; check(full, 1, 4096); check(full, 1, 4095);
    will_range_t big[] = {{0,4097}}; check(big, 1, 5000);
    will_range_t zero[] = {{0,0}}; check(zero, 1, 0);
    will_range_t edge[] = {{UINT32_MAX-4,4}}; check(edge, 1, 4);
    will_range_t overflow[] = {{UINT32_MAX-3,4}}; check(overflow, 1, 4);
    will_range_t maximum[] = {{UINT32_MAX,1}}; check(maximum, 1, 1);
    check(NULL, 1, 10); check(a, 0, 10); check(a, SPAN_FIELDS+1, 100);
    for (unsigned iter = 0; iter < 100000; ++iter) {
        will_range_t r[SPAN_FIELDS]; unsigned n = 1 + rnd() % SPAN_FIELDS;
        uint32_t base = (iter % 4 == 0) ? UINT32_MAX - 5000u : rnd() % 100000u;
        for (unsigned i = 0; i < n; ++i) {
            r[i].offset = base + rnd() % 5001u;
            r[i].length = rnd() % 1100u;
        }
        check(r, n, rnd() % 6000u);
    }
    puts("100000 randomized comparisons and boundary cases passed");
    return 0;
}
