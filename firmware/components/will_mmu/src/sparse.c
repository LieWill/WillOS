#include "pma.h"
#include "esp_heap_caps.h"
#include "esp_mmu_map.h"
#include "esp_cache.h"
#include "sdkconfig.h"
#if !CONFIG_ESPTOOLPY_FLASHSIZE_8MB && !CONFIG_ESPTOOLPY_FLASHSIZE_16MB && !CONFIG_ESPTOOLPY_FLASHSIZE_32MB
#error "Buddy lab layout needs at least 8 MiB Flash"
#endif
#include <stdlib.h>
#include <string.h>

/* The heap alias stays private and cold until the application alias is
 * unmapped. MMU mappings are registered with IDF, including their VA. */
static void *frames[16];
static unsigned resident;
unsigned will_frame_mask(void) { return resident; }

/* An invalid MSPI entry can signal a bus error even on a denied load.
 * Reserve the VA with read-only Flash placeholders. No Flash writes. */
static bool guard(will_mmu_window_t *w, unsigned i) {
    void *out = NULL;
    uintptr_t va = (uintptr_t)w->application + i*w->page_size;
    return esp_mmu_map_virt(va,0x600000+i*w->page_size,w->page_size,
        MMU_TARGET_FLASH0,MMU_MEM_CAP_READ | MMU_MEM_CAP_8BIT,0,&out)==ESP_OK &&
        (uintptr_t)out==va;
}
bool will_guard_open(will_mmu_window_t *w) {
    for (unsigned i=0;i<w->pages;i++) {
        if (guard(w,i)) continue;
        while (i) ESP_ERROR_CHECK(esp_mmu_unmap(w->application + (--i)*w->page_size));
        return false;
    }
    return true;
}
void will_guard_close(will_mmu_window_t *w) {
    for (unsigned i=0;i<w->pages;i++)
        ESP_ERROR_CHECK(esp_mmu_unmap(w->application + i*w->page_size));
}

bool will_frame_bind(will_mmu_window_t *w, unsigned i) {
    if (!w || !w->faultable || i >= w->pages || i >= 16 || frames[i]) return false;
    size_t n = w->page_size;
    void *p = heap_caps_aligned_alloc(n, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) return false;
    memset(p, 0, n);
    esp_paddr_t pa;
    mmu_target_t target;
    void *va = w->application + i*n, *out = NULL;
    if (esp_cache_msync(p,n,ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                           ESP_CACHE_MSYNC_FLAG_INVALIDATE) != ESP_OK ||
        esp_mmu_vaddr_to_paddr(p,&pa,&target) != ESP_OK ||
        target != MMU_TARGET_PSRAM0 || pa % n || esp_mmu_unmap(va)!=ESP_OK) {
        heap_caps_free(p);
        return false;
    }
    if (esp_mmu_map_virt((uintptr_t)va,pa,n,target,
            MMU_MEM_CAP_READ | MMU_MEM_CAP_WRITE | MMU_MEM_CAP_8BIT,
            ESP_MMU_MMAP_FLAG_PADDR_SHARED,&out) != ESP_OK) {
        if (!guard(w,i)) abort();
        heap_caps_free(p);
        return false;
    }
    if (out != va) abort();
    frames[i] = p;
    resident |= 1u<<i;
    return true;
}

void will_frame_release(will_mmu_window_t *w, unsigned i) {
    if (!w || !w->faultable || i >= w->pages || i >= 16) abort();
    if (!(resident & (1u<<i))) return;
    if (!will_pma_set(i,false) || !will_mmu_sync(w,i) ||
        esp_mmu_unmap(w->application + i*w->page_size) != ESP_OK) abort();
    if (!guard(w,i)) abort();
    heap_caps_free(frames[i]);
    frames[i] = NULL;
    resident &= ~(1u<<i);
}
