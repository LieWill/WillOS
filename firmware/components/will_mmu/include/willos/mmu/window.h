#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Exclusive, page-aligned storage. During a transfer use will_mmu_copy
 * for frozen storage. PMA applies to both kernel and application code. */
typedef struct {
    uint8_t *storage, *application;
    size_t page_size, pages;
    bool faultable;
} will_mmu_window_t;
bool will_mmu_open(will_mmu_window_t *, uint64_t base, size_t page_size,
                   size_t pages);
void will_mmu_close(will_mmu_window_t *);
bool will_mmu_access(will_mmu_window_t *, unsigned page, bool enable);
bool will_mmu_sync(will_mmu_window_t *, unsigned page);
/* Service task only. Local buffer must be outside the window. NULL on
 * input zeros the range. Never leave a frozen region open across a yield. */
#ifdef CONFIG_WILL_PMA_WINDOW
uint32_t will_pma_peak_cycles(void);
#endif
bool will_mmu_copy(will_mmu_window_t *, unsigned page, size_t offset,
                   void *local, size_t bytes, bool to_window);

#ifdef CONFIG_WILL_PMA_BUDDY
typedef struct {
    unsigned resident, eligible, allowed, hits, misses, drops;
} will_pma_stats_t;
will_pma_stats_t will_pma_stats(void);
bool will_frame_bind(will_mmu_window_t *, unsigned);
void will_frame_release(will_mmu_window_t *, unsigned);
void will_pma_pin(unsigned page, bool pin);
#endif
