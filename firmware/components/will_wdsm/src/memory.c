#include "memory_internal.h"
#include <stdlib.h>
#include <string.h>
#ifndef CONFIG_WILL_WDSM_MULTI_FAULT
bool will_mem_peer_fault_early_wake(will_wdsm_memory_t *m,bool enabled){(void)m;return !enabled;}
bool will_mem_peer_fault_early_wake_enabled(const will_wdsm_memory_t *m){(void)m;return false;}
#endif

will_wdsm_memory_t *will_wdsm_memory_create(will_wcp_t *net, will_txn_t *txn,
                                            will_gaddr_space_t *directory) {
    const will_member_view_t *view = will_txn_view(txn);
    if (!net || !view || !directory)
        return NULL;
    will_wdsm_memory_t *memory = calloc(1, sizeof(*memory));
    if (!memory)
        return NULL;
    memory->net = net;
    memory->txn = txn;
    memory->directory = directory;
    memory->local = will_wcp_local_id(net);
    if (!ownership_start(memory)) {
        free(memory);
        return NULL;
    }
    return memory;
}

void will_wdsm_memory_destroy(will_wdsm_memory_t *memory) {
    if (!memory)
        return;
    ownership_stop(memory);
    free(memory);
}

void will_wdsm_memory_poll(will_wdsm_memory_t *memory, uint64_t now) {
    if (!memory || now < memory->now)
        return;
    memory->now = now;
    ownership_poll(memory);
}
