#pragma once
#include "willos/mm/page_pool.h"
#include <stdint.h>
uintptr_t will_pair_guard_prepare(void);
bool will_pair_guard_bind(will_page_pool_t *p);
bool will_pair_guard_bound(const will_page_pool_t *p);
void *will_pair_guard_addr(const will_page_pool_t *p,unsigned page);
/* Mode4 only: existing single PSRAM allocation remains the canonical page. */
bool will_pair_guard_single(const will_page_pool_t *p);
bool will_pair_guard_single_bytes(will_page_pool_t *p,unsigned page,void *private_buffer,bool write);
bool will_pair_guard_copy(will_page_pool_t *p,unsigned page,uint8_t *store,bool grant);
void will_pair_guard_close(will_page_pool_t *p);
void will_pair_guard_sample_single(unsigned *,unsigned *,unsigned *);
void will_pair_guard_sample(unsigned *grants,unsigned *revokes,unsigned *longest,bool *open);
void will_pair_fault_sample(unsigned *loads,unsigned *stores,unsigned *restores,uintptr_t *pc);

bool will_pair_guard_mode(unsigned);
unsigned will_pair_guard_get_mode(void);
