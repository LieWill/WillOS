#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "memory_internal.h"
#include "willos/mmu/window.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>

void test_pma_transport(void);
bool __real_will_gaddr_locate(const will_gaddr_space_t *, will_gaddr_t,
                             will_page_id_t *, uint32_t *);
will_status_t __real_will_gaddr_query(const will_gaddr_space_t *, will_page_id_t,
                                     will_page_entry_t *);
will_status_t __real_will_vmem_resolve(will_wdsm_memory_t *, will_mem_ref_t,
    uintptr_t, uint16_t, will_gaddr_done_t, void *);

enum { REGION = 4 * 65536 };
static will_mmu_window_t w;
static will_wdsm_memory_t memory;
static atomic_bool finished;
static unsigned page, offset, hits;
static bool write_op, fail;
static uint32_t value;

bool __wrap_will_gaddr_locate(const will_gaddr_space_t *space,
                              will_gaddr_t address, will_page_id_t *id,
                              uint32_t *off) {
    if (space)
        return __real_will_gaddr_locate(space, address, id, off);
    *id = page;
    *off = 0;
    return address == (uintptr_t)w.application + page * REGION;
}
will_status_t __wrap_will_gaddr_query(const will_gaddr_space_t *space,
                                      will_page_id_t id,
                                      will_page_entry_t *entry) {
    if (space)
        return __real_will_gaddr_query(space, id, entry);
    *entry = (will_page_entry_t){
        .state = WILL_PAGE_OWNED, .generation = 1, .bytes = REGION};
    return WILL_OK;
}
/* Replace the remote peer and directory only. Keep real PMA, vector,
 * service dispatch, blocked task and instruction retry. */
will_status_t __wrap_will_vmem_resolve(will_wdsm_memory_t *m,
                                       will_mem_ref_t ref, uintptr_t fault,
                                       uint16_t timeout, will_gaddr_done_t done,
                                       void *ctx) {
    if (m != &memory)
        return __real_will_vmem_resolve(m, ref, fault, timeout, done, ctx);
    assert(fault == ref.address + offset && will_fault_pinned(m, page));
    hits++;
    vTaskDelay(2);
    if (fail)
        return WILL_ERR_TIMEOUT;
    uint32_t seed = 42;
    will_mmu_copy(&w, page, offset, &seed, sizeof(seed), true);
    assert(will_mmu_sync(&w, page));
    assert(will_mmu_access(&w, page, true));
    done(WILL_OK, page, ctx);
    return WILL_OK;
}
static void access_word(void *ptr, uint32_t bytes, void *ctx) {
    volatile uint32_t *p = (void *)((uint8_t *)ptr + offset);
    if (write_op)
        *p = 85;
    value = *p;
    *p = value + 1;
}
static void worker(void *ctx) {
    for (page = 0; page < 4; page++) {
        will_mem_ref_t ref = {(uintptr_t)w.application + page * REGION, 1};
        for (unsigned i = 0; i < 16; i++) {
            offset = (i / 4) * 65536 + ((i & 2) ? 65532 : 0);
            write_op = i & 1;
            unsigned prior = hits;
            assert(will_vmem_run(&memory, ref, 2000, access_word, NULL) ==
                   WILL_OK);
            assert(hits == prior + 1 && value == (write_op ? 85 : 42));
            assert(will_mmu_access(&w, page, false));
            assert(will_mmu_sync(&w, page));
            uint32_t readback;
            will_mmu_copy(&w, page, offset, &readback, 4, false);
            assert(readback == value + 1);
        }
        printf("region %u PASS hits=%u\n", page, hits);
        fail = true;
        assert(will_vmem_run(&memory, ref, 2000, access_word, NULL) ==
               WILL_ERR_TIMEOUT);
        fail = false;
        ref.generation = 2;
        assert(will_vmem_run(&memory, ref, 2000, access_word, NULL) ==
               WILL_ERR_STALE);
    }
    finished = true;
    vTaskDelete(NULL);
}
void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(2500));
    printf("WillOS PMA start\n");
    assert(!will_mmu_open(&w, CONFIG_WILL_PSRAM_BASE + 1, REGION, 4));
    assert(!w.storage && !w.application);
    puts("PMA invalid base rejected");
    assert(will_mmu_open(&w, CONFIG_WILL_PSRAM_BASE, REGION, 4));
    for (unsigned i = 0; i < REGION; i += 4096)
        assert(will_mmu_copy(&w, 0, i, NULL, 4096, true));
    printf("chunk=%d peak_cycles=%lu\n", CONFIG_WILL_PMA_COPY_CHUNK,
           (unsigned long)will_pma_peak_cycles());
    will_fault_start(&memory);
    assert(xTaskCreate(worker, "app", 6144, NULL, 3, NULL) == pdPASS);
    while (!finished) {
        will_fault_poll(&memory);
        vTaskDelay(1);
    }
    will_fault_stop(&memory);
    will_mmu_close(&w);
    test_pma_transport();
    printf("WillOS PMA PASS hits=%u\n", hits);
}
