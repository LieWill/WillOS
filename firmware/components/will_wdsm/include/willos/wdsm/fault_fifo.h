#pragma once
#include <stdbool.h>
#include <stdint.h>
/* Bounded ready queues need ordering, not another heap-backed FIFO. A
 * wrapping fault publication ticket is compared on a half-range; peer
 * business IDs never wrap and therefore use ordinary unsigned ordering. */
static inline bool will_fault_fifo_before(uint32_t a,uint32_t b,bool wrapping){
    return wrapping ? a!=b && (uint32_t)(b-a)<UINT32_C(0x80000000) : a<b;
}
static inline int will_fault_fifo_pick(const uint32_t *order,unsigned ready,
                                        unsigned count,bool wrapping){
    int best=-1;
    for(unsigned i=0;i<count;++i)if(ready&(1u<<i)){
        if(best<0 || will_fault_fifo_before(order[i],order[best],wrapping))best=(int)i;
    }
    return best;
}

/* Independent fault waiter keeps its own deadline; an operation can
 * share a terminal success only while that waiter remains eligible. */
static inline bool will_fault_fifo_waiter_live(uint64_t now,uint64_t deadline){
    return now<deadline;
}
static inline uint64_t will_fault_fifo_bound(uint64_t requested,uint64_t hard){
    return requested<hard?requested:hard;
}
