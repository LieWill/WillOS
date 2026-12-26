#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include <stdio.h>
#include <string.h>

extern const will_code_manifest_t will_pages;
extern const uint8_t *const chain_images[];
static will_status_t fetch(void *ctx, const will_code_page_t *p, unsigned off,
                           void *dst, unsigned n) {
    (void)ctx;
    if (!p->unit.id || p->unit.id > 15 || off > p->unit.byte_size ||
        n > p->unit.byte_size - off)
        return WILL_ERR_INVALID;
    memcpy(dst, chain_images[p->unit.id - 1] + off, n);
    return WILL_OK;
}
static bool run(unsigned id, unsigned depth, will_status_t expected,
                unsigned faults) {
    uint32_t value = UINT32_MAX;
    will_status_t rc = will_wcode_run(id, 1, depth, 0, 0, &value);
    will_code_stats_t s = will_wcode_fault_stats();
    printf("chain,id=%u,depth=%u,status=%d,value=%lu,faults=%llu,evictions=%"
           "llu,unmaps=%llu\n",
           id, depth, rc, (unsigned long)value, s.faults, s.evictions,
           s.unmaps);
    return rc == expected && value == (expected ? UINT32_MAX : depth) &&
           s.faults == faults;
}
void app_main(void) {
    if (will_pages.count != 15 || will_wcode_start(&will_pages, fetch, NULL))
        return;
#ifdef WCODE_NEGATIVE_TEST
    if (!run(15, 1, WILL_OK, 1))
        return;
    uintptr_t pc;
    if (will_wcode_resolve(&will_pages, 99, 1, &pc))
        return;
    printf("T07 expected illegal pc=%08lx\n", (unsigned long)pc);
    fflush(stdout);
    uint32_t v;
    will_status_t rc = will_wcode_run(15, 1, 2, 0, 0, &v);
    printf("T07 FAIL illegal returned %d\n", rc);
#else
    if (!run(1, 14, WILL_OK, 14) || !run(1, 14, WILL_OK, 14) ||
        !run(1, 15, WILL_ERR_NO_SPACE, 14))
        return;
    uint64_t before = will_wcode_fault_stats().evictions;
    if (!run(15, 1, WILL_OK, 15) ||
        will_wcode_fault_stats().evictions != before + 1 ||
        !run(1, 14, WILL_OK, 29) ||
        will_wcode_fault_stats().evictions != before + 2)
        return;
    puts("T07 chain PASS");
    uint32_t value = 0;
    will_code_stats_t prior = will_wcode_fault_stats();
    will_status_t rc = will_wcode_run_replaceable(1, 1, 15, 0, 0, &value);
    will_code_stats_t after = will_wcode_fault_stats();
    printf("T08 status=%d value=%lu faults=%llu evictions=%llu\n", rc,
           (unsigned long)value, after.faults - prior.faults,
           after.evictions - prior.evictions);
    if (!rc && value == 15 && after.faults >= prior.faults + 2 &&
        after.evictions >= prior.evictions + 2)
        puts("T08 return PASS");
#endif
}
