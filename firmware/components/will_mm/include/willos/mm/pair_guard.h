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

/* Mode6 reserves the complete application range before the ordinary pool is opened. */
uintptr_t will_pair_guard_prepare_range(void);
bool will_pair_guard_range_prepared(void);
bool will_pair_guard_cancel_prepare(void);
bool will_pair_guard_range(const will_page_pool_t *);
bool will_pair_guard_end_scope(will_page_pool_t *);

/* Read-only diagnostics: nr grants, per-slot first/count, hardware readback. */
bool will_pair_guard_range_sample(unsigned first[3],unsigned count[3],bool *wide_deny);

bool will_pair_guard_copy_live(will_page_pool_t *,unsigned page,uint32_t offset,void *private_buffer,size_t n,bool write);

bool will_pair_guard_private_buffer(const will_page_pool_t *,const void *,size_t);

#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#include "willos/mm/pma_range_model.h"
/* Single-core scheduler hook; caller cannot be preempted. Null means deny. */
bool will_pair_guard_switch_scope(const will_pma_range_model_t *,const uint32_t authorized[8],bool *changed);
#endif
