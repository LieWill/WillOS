#include "dma_bounce.h"
#include "willos/port/flash_gate.h"
#include "esp_async_memcpy.h"
#include "esp_cache.h"
#include "esp_efuse.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"
#include <stdlib.h>
#include <stdatomic.h>

enum { ACTIVE, WAITING, DONE };
#include <string.h>

#if !defined(CONFIG_IDF_TARGET_ESP32C61) || !SOC_AHB_GDMA_SUPPORTED || !SOC_PSRAM_DMA_CAPABLE
#error "WCODE async DMA requires ESP32-C61 AHB GDMA with PSRAM access"
#endif

struct will_wcode_dma {
    async_memcpy_handle_t handle;
    SemaphoreHandle_t completed;
    StaticSemaphore_t signal;
    bool pending;
    atomic_uint state;
};
void *will_wcode_dma_space_alloc(size_t bytes) {
    /* Preserve ESP-IDF's ordinary allocation placement/threshold policy,
     * but request alignment and initialize like calloc. */
    void *p = aligned_alloc(WILL_WCODE_DMA_ALIGN, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
void *will_wcode_dma_bounce_alloc(size_t bytes) {
    return heap_caps_aligned_alloc(WILL_WCODE_DMA_ALIGN, bytes,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
}
bool will_wcode_dma_source(const void *p, size_t n) {
    return p && n && esp_ptr_external_ram(p) && esp_ptr_dma_ext_capable(p) &&
           esp_ptr_external_ram((const uint8_t *)p + n - 1) &&
           esp_ptr_dma_ext_capable((const uint8_t *)p + n - 1);
}
static bool completed_isr(async_memcpy_handle_t handle, async_memcpy_event_t *event, void *arg) {
    (void)handle;
    (void)event;
    /* RX EOF merge/cache synchronization is complete. Release the
     * system Flash gate before waking the waiting loader. On C61 the
     * task cannot run until the GDMA ISR finishes returning the ticket. */
    bool gate_ready = will_port_flash_gate_leave_from_isr();
    BaseType_t ready = pdFALSE;
    will_wcode_dma_t *d = arg;
    /* C61 is single core. Only signal a task that actually armed a wait. */
    if (atomic_exchange(&d->state, DONE) == WAITING)
        xSemaphoreGiveFromISR(d->completed, &ready);
    return gate_ready || ready == pdTRUE;
}
will_wcode_dma_t *will_wcode_dma_open(void) {
    /* The ordinary PSRAM allocator may produce encrypted memory. Do not
     * assume raw GDMA's encryption semantics: keep the CPU path when the
     * device enables Flash/PSRAM encryption. */
    if (xPortInIsrContext() || !xPortCanYield() || esp_efuse_is_flash_encryption_enabled())
        return NULL;
    will_wcode_dma_t *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!d) return NULL;
    atomic_init(&d->state, DONE);
    d->completed = xSemaphoreCreateBinaryStatic(&d->signal);
    async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
    cfg.backlog = 1; /* one outstanding transaction; no unbounded queue */
    cfg.dma_burst_size = 16; /* C61 PSRAM supports at most 32-byte bursts */
    if (!d->completed || esp_async_memcpy_install_gdma_ahb(&cfg, &d->handle) != ESP_OK) {
        if (d->completed) vSemaphoreDelete(d->completed);
        free(d);
        return NULL;
    }
    return d;
}
static bool aligned(const void *p, size_t n) {
    size_t line = esp_cache_get_line_size_by_addr(p);
    /* Cache synchronization and GDMA descriptors may have stricter
     * alignment than a word. Refuse instead of assuming a cache geometry. */
    return (((uintptr_t)p | n) & (WILL_WCODE_DMA_ALIGN - 1u)) == 0 &&
           (!line || ((uintptr_t)p % line == 0 && n % line == 0));
}
bool will_wcode_dma_submit(will_wcode_dma_t *d, void *dst,
                                           const void *src, size_t n) {
    if (!d || d->pending || !n || xPortInIsrContext() || !xPortCanYield() ||
        !will_wcode_dma_source(src, n) || !esp_ptr_in_dram(dst) ||
        !esp_ptr_dma_capable(dst) ||
        !esp_ptr_dma_capable((uint8_t *)dst + n - 1) ||
        !aligned(src, n) || !aligned(dst, n))
        return false;
    /* The IDF AHB driver performs source cache writeback before queueing
     * and merges/synchronizes RX before invoking the completion callback.
     * Its ISR is not cache-safe; submit from a normal task with cache on,
     * and never begin a WCODE Flash operation until completion is observed.
     * In ESP-IDF 6.1.1 a non-OK submission is not queued. */
    if (!will_port_flash_gate_enter()) return false;
    atomic_store(&d->state, ACTIVE);
    if (esp_async_memcpy(d->handle, dst, (void *)src, n, completed_isr,
                         d) != ESP_OK) {
        will_port_flash_gate_leave();
        return false;
    }
    d->pending = true;
    return true;
}
bool will_wcode_dma_wait(will_wcode_dma_t *d) {
    if (!d || !d->pending) return false;
    unsigned expected = ACTIVE;
    if (atomic_compare_exchange_strong(&d->state, &expected, WAITING)) {
        TickType_t wait = pdMS_TO_TICKS(WILL_WCODE_DMA_TIMEOUT_MS);
        if (xSemaphoreTake(d->completed, wait ? wait : 1) != pdTRUE) return false;
    } else if (expected != DONE) {
        return false;
    }
    d->pending = false;
    return true;
}
bool will_wcode_dma_poll(will_wcode_dma_t *d) {
    if (!d || !d->pending) return true;
    /* Only reached after a timed-out armed wait. Consume its late signal. */
    if (xSemaphoreTake(d->completed, 0) != pdTRUE) return false;
    d->pending = false;
    return true;
}
bool will_wcode_dma_close(will_wcode_dma_t *d) {
    /* No public cancellation in IDF 6.1.1; uninstall rejects a running
     * driver. Never free the semaphore or buffers on either failure. */
    if (!d || d->pending || esp_async_memcpy_uninstall(d->handle) != ESP_OK)
        return false;
    vSemaphoreDelete(d->completed);
    free(d);
    return true;
}
