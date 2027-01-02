#ifndef WILLOS_WDSM_MEMORY_INTERNAL_H
#define WILLOS_WDSM_MEMORY_INTERNAL_H

#include "willos/wdsm/memory.h"

struct will_wdsm_memory {
    will_wcp_t *net;
    will_txn_t *txn;
    will_gaddr_space_t *directory;
    will_node_id_t local;
    uint64_t now;
    struct ownership *managed;
    struct peer_pages *peer;
};

/* ESP-NOW dispatches frames after WCP poll but before the service poll. */
static inline uint64_t memory_now(const will_wdsm_memory_t *memory) {
    return will_wcp_service_now_ms(memory->net, memory->now);
}

static inline uint8_t memory_leader(const will_wdsm_memory_t *memory) {
    return will_txn_view(memory->txn)->leader.leader_id;
}

void ownership_wake(will_wdsm_memory_t *);
bool ownership_start(will_wdsm_memory_t *);
void ownership_poll(will_wdsm_memory_t *);
void ownership_stop(will_wdsm_memory_t *);
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
void will_fault_start(will_wdsm_memory_t *);
void will_fault_poll(will_wdsm_memory_t *);
void will_fault_flush(will_wdsm_memory_t *);
bool will_fault_fifo_set(will_wdsm_memory_t *,bool);
uint64_t will_fault_deadline(const will_wdsm_memory_t *);
bool will_fault_ready(const will_wdsm_memory_t *);
bool ownership_pinned(const will_wdsm_memory_t *, unsigned);
bool will_fault_pinned(will_wdsm_memory_t *,unsigned);
void will_fault_stop(will_wdsm_memory_t *);
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
bool will_guard_range(const will_wdsm_memory_t *);
bool will_guard_end_scope(will_wdsm_memory_t *);
will_status_t will_guard_scope_validate(will_wdsm_memory_t *,will_mem_ref_t,will_page_id_t *,uint32_t *,bool *);
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
void will_guard_scope_mark_dirty(will_wdsm_memory_t *,will_page_id_t);
bool will_guard_fault_extend(will_wdsm_memory_t *,will_mem_ref_t,will_gaddr_done_t,void *,uint64_t);
#endif
bool will_guard_scope_pregrant(will_wdsm_memory_t *,const will_page_id_t *,unsigned count);
bool will_fault_resolution_allowed(const will_wdsm_memory_t *,will_mem_ref_t,uintptr_t);
#endif
#endif
#endif
