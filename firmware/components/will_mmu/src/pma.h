#pragma once
#include "willos/mmu/window.h"
bool will_pma_start(will_mmu_window_t *);
void will_pma_stop(void);
bool will_pma_set(unsigned page, bool enable);
bool will_pma_copy(unsigned page, void *shared, void *local, size_t bytes,
                   bool to_window);
unsigned will_frame_mask(void);
bool will_guard_open(will_mmu_window_t *);
void will_guard_close(will_mmu_window_t *);
