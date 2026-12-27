#ifndef ESP_PLATFORM
#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#else
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mmu_map.h"
#include "soc/ext_mem_defs.h"
#endif
#include "willos/mmu/window.h"
#include <stdlib.h>
#include <string.h>
#ifdef CONFIG_WILL_PMA_WINDOW
#include "pma.h"
#endif

bool will_mmu_open(will_mmu_window_t *w, uint64_t base, size_t size,
                   size_t pages) {
    if (!w || w->storage || !base || !size || (size & (size - 1)) ||
        base % size || !pages || pages > SIZE_MAX / size ||
        base > UINTPTR_MAX - (size * pages - 1))
        return false;
#ifdef CONFIG_WILL_PMA_BUDDY
    if (pages != 16 || size != 65536 || base != 0x43c00000 ||
        SOC_MMU_PAGE_SIZE != size) return false;
    uint8_t *va = (void *)(uintptr_t)base;
    *w = (will_mmu_window_t){va, va, size, pages, true};
    if (will_pma_start(w)) {
        if (will_guard_open(w)) return true;
        will_pma_stop();
    }
    *w = (will_mmu_window_t){0};
    return false;
#else
    size_t bytes = size * pages;
#ifdef ESP_PLATFORM
#ifdef CONFIG_WILL_PMA_WINDOW
    if (pages != 4 || size < SOC_MMU_PAGE_SIZE || size > 4 * SOC_MMU_PAGE_SIZE)
#else
    if (size != SOC_MMU_PAGE_SIZE)
#endif
        return false;
    uint8_t *p = heap_caps_aligned_alloc(size, bytes,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI("will_mmu", "PSRAM window %p expected %p, page=%u entries=%u", p,
             (void *)(uintptr_t)base, (unsigned)size,
             (unsigned)SOC_MMU_ENTRY_NUM);
    if (!p) {
        ESP_LOGE("will_mmu", "PSRAM reservation failed bytes=%u", (unsigned)bytes);
        return false;
    }
    if ((uintptr_t)p != base) {
        ESP_LOGE("will_mmu", "unexpected PSRAM address %p expected %p", p, (void *)(uintptr_t)base);
        heap_caps_free(p);
        return false;
    }
    for (size_t i = 0; i < bytes; i += SOC_MMU_PAGE_SIZE) {
        esp_paddr_t physical;
        mmu_target_t target;
        if (esp_mmu_vaddr_to_paddr(p + i, &physical, &target) != ESP_OK ||
            target != MMU_TARGET_PSRAM0 || physical % SOC_MMU_PAGE_SIZE) {
            ESP_LOGE("will_mmu", "invalid PSRAM mapping offset=%u", (unsigned)i);
            heap_caps_free(p);
            return false;
        }
    }
    *w = (will_mmu_window_t){p, p, size, pages, false};
    memset(p, 0, bytes);
#ifdef CONFIG_WILL_PMA_WINDOW
    if (!will_pma_start(w)) {
        ESP_LOGE("will_mmu",
                 "PMA layout unavailable, check bootloader and app SDK");
        heap_caps_free(p);
        *w = (will_mmu_window_t){0};
        return false;
    }
    w->faultable = true;
#endif
#else
    if (size % sysconf(_SC_PAGESIZE))
        return false;
    int fd = memfd_create("will-vmem", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    if (ftruncate(fd, bytes)) {
        close(fd);
        return false;
    }
    void *want = (void *)(uintptr_t)base;
    void *app =
        mmap(want, bytes, PROT_NONE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    if (app != want) {
        if (app != MAP_FAILED)
            munmap(app, bytes);
        close(fd);
        return false;
    }
    void *kernel = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (kernel == MAP_FAILED) {
        munmap(app, bytes);
        return false;
    }
    *w = (will_mmu_window_t){kernel, app, size, pages, true};
#endif
    return true;
#endif
}
bool will_mmu_sync(will_mmu_window_t *w, unsigned page) {
    if (!w || page >= w->pages)
        return false;
#ifdef ESP_PLATFORM
    return esp_cache_msync(w->storage + page * w->page_size, w->page_size,
                           ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                               ESP_CACHE_MSYNC_FLAG_INVALIDATE) == ESP_OK;
#else
    return true; /* Coherent MAP_SHARED aliases. */
#endif
}
bool will_mmu_access(will_mmu_window_t *w, unsigned page, bool enable) {
    if (!w || page >= w->pages)
        return false;
#ifdef CONFIG_WILL_PMA_WINDOW
    return will_pma_set(page, enable);
#elif defined(ESP_PLATFORM)
    /* IDF owns this mapping. Permission is enforced at scoped access only. */
    (void)enable;
    return !w->faultable;
#else
    return mprotect(w->application + page * w->page_size, w->page_size,
                    enable ? PROT_READ | PROT_WRITE : PROT_NONE) == 0;
#endif
}
void will_mmu_close(will_mmu_window_t *w) {
    if (!w || !w->storage)
        return;
#ifdef ESP_PLATFORM
#ifdef CONFIG_WILL_PMA_WINDOW
#ifdef CONFIG_WILL_PMA_BUDDY
    for (unsigned i=0;i<w->pages;++i) will_frame_release(w,i);
    will_guard_close(w);
#endif
    will_pma_stop();
#endif
#ifndef CONFIG_WILL_PMA_BUDDY
    heap_caps_free(w->storage);
#endif
#else
    munmap(w->application, w->pages * w->page_size);
    munmap(w->storage, w->pages * w->page_size);
#endif
    *w = (will_mmu_window_t){0};
}

bool will_mmu_copy(will_mmu_window_t *w, unsigned page, size_t offset,
                   void *local, size_t bytes, bool to_window) {
    if (!w || !w->storage || page >= w->pages || offset > w->page_size ||
        bytes > w->page_size - offset || (!local && !to_window))
        abort();
    uint8_t *shared = w->storage + page * w->page_size + offset;
#ifdef CONFIG_WILL_PMA_WINDOW
    return will_pma_copy(page, shared, local, bytes, to_window);
#else
    if (!local)
        memset(shared, 0, bytes);
    else if (to_window)
        memcpy(shared, local, bytes);
    else
        memcpy(local, shared, bytes);
    return true;
#endif
}
