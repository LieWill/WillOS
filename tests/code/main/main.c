#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#ifdef CONFIG_WILL_CODE_TRAP_SWEEP
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#include <stdio.h>
#include <string.h>
extern const will_code_manifest_t will_pages;
extern const uint8_t first[] asm("_binary_page_1_bin_start");
extern const uint8_t second[] asm("_binary_page_2_bin_start");
static will_status_t pull(void *ctx, const will_code_page_t *p, unsigned off,
                          void *dst, unsigned n) {
    (void)ctx;
    memcpy(dst, (p->unit.id == 1 ? first : second) + off, n);
    printf("source page=%lu bytes=%u\n", (unsigned long)p->unit.id, n);
    return WILL_OK;
}
void app_main(void) {
    will_status_t rc = will_wcode_start(&will_pages, pull, NULL);
    printf("WCODE init=%d\n", rc);
    if (rc)
        return;
#ifdef CONFIG_WILL_CODE_TRAP_SWEEP
    for (unsigned page = 0; page < 32; ++page) {
        for (unsigned off = 0; off < WILL_CODE_SIZE; off += 2) {
            uintptr_t pc = WILL_CODE_BASE + page * WILL_CODE_SIZE + off;
            if (will_wcode_probe_trap(pc) != WILL_OK) {
                printf("TRAP FAIL pc=%08lx\n", (unsigned long)pc);
                return;
            }
            if (!(off & 0xfff))
                vTaskDelay(1);
        }
        printf("TRAP page=%u probes=32768 PASS\n", page);
    }
    puts("TRAP aliases=32 probes=1048576 PASS");
#elif defined(CONFIG_WILL_CODE_TRAP_PROBE)
    static const unsigned offsets[] = {0, 2, 0x120, 0x8002, 0xfffc, 0xfffe};
    for (unsigned page = 0; page < 32; ++page)
        for (unsigned k = 0; k < sizeof offsets / sizeof offsets[0]; ++k) {
            uintptr_t pc = WILL_CODE_BASE + page * WILL_CODE_SIZE + offsets[k];
            if (will_wcode_probe_trap(pc) != WILL_OK) {
                printf("TRAP FAIL pc=%08lx\n", (unsigned long)pc);
                return;
            }
        }
    puts("TRAP aliases=32 probes=192 PASS");
#endif
#ifdef CONFIG_WILL_CODE_TRAP
    const unsigned runs = 10001;
#else
    const unsigned runs = 2;
#endif
    for (unsigned i = 0; i < runs; i++) {
        uint32_t value = 0;
        rc = will_wcode_run(100, 1, 21, 0, 0, &value);
        will_code_stats_t st = will_wcode_fault_stats();
        if (!i || i == runs - 1)
            printf(
                "WCODE run=%u status=%d result=%lu faults=%llu downloads=%llu "
                "flash=%llu\n",
                i, rc, (unsigned long)value, st.faults, st.downloads,
                st.flash_hits);
#ifdef CONFIG_WILL_CODE_TRAP
        if (rc || value != 43 || st.faults != 2)
#else
        if (rc || value != 43 || st.faults != 2 * (i + 1))
#endif
            return;
    }
    puts("WCODE PASS");
}
