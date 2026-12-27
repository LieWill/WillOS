#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include <stdio.h>

extern const will_code_manifest_t will_pages;
static will_code_manifest_t test;
static will_code_page_t pages[2];
static unsigned missing;

static will_status_t offline(void *ctx, const will_code_page_t *page,
                             unsigned offset, void *dst, unsigned n) {
    (void)ctx;
    (void)offset;
    (void)dst;
    (void)n;
    missing = page->unit.id;
    return WILL_ERR_OFFLINE;
}

void app_main(void) {
    if (will_pages.count != 2 || will_pages.pages[1].unit.id != 2)
        return;
    test = will_pages;
    pages[0] = test.pages[0];
    pages[1] = test.pages[1];
    /* Only the RAM directory changes. Force a stale page without erasing it. */
    pages[1].layout[0] ^= 1;
    test.pages = pages;
    will_status_t rc = will_wcode_start(&test, offline, NULL);
    if (rc) {
        printf("WCODE miss init=%d\n", rc);
        return;
    }
    for (unsigned i = 0; i < 2; ++i) {
        missing = 0;
        uint32_t value = UINT32_MAX;
        rc = will_wcode_run(100, 1, 21, 0, 0, &value);
        will_code_stats_t st = will_wcode_fault_stats();
        printf("miss,run=%u,page=%u,status=%d,flash=%llu,erases=%llu,writes=%"
               "llu\n",
               i, missing, rc, st.flash_hits, st.erases, st.writes);
        if (rc != WILL_ERR_OFFLINE || missing != 2 || value != UINT32_MAX ||
#ifdef CONFIG_WILL_CODE_TRAP
            st.flash_hits != 1 ||
#else
            st.flash_hits != i + 1 ||
#endif
            st.erases || st.writes || st.downloads)
            return;
    }
    puts("WCODE offline miss PASS");
}
