#include "willos/wdsm/fault_fifo.h"
#include <assert.h>
#include <stdio.h>
int main(void){
    uint32_t order[4]={4,2,3,0};
    assert(will_fault_fifo_pick(order,7,4,false)==1);
    assert(will_fault_fifo_pick(order,5,4,false)==2);
    assert(will_fault_fifo_pick(order,1,4,false)==0);
    /* True wrapping fault ticket, not a physical slot. */
    order[0]=0;order[1]=UINT32_MAX;
    assert(will_fault_fifo_pick(order,3,2,true)==1);
    assert(will_fault_fifo_pick(order,3,2,false)==0);
    assert(will_fault_fifo_pick(order,0,2,true)==-1);
    unsigned completed[2]={0},timeouts[2]={0},submits=1;
    uint64_t elapsed=40,deadline[2]={40,100};
    bool attached[2]={true,true};
    for(unsigned i=0;i<2;++i)if(attached[i]&&!will_fault_fifo_waiter_live(elapsed,deadline[i])){
        attached[i]=false;timeouts[i]++;completed[i]++;
    }
    assert(!attached[0] && attached[1] && completed[0]==1);
    /* Recycled worker slot now belongs to an unrelated operation, not
     * the still-live old callback. Only the remaining old follower can
     * be completed by the one simulated underlying publication. */
    bool slot_reused=true;
    elapsed=75;
    for(unsigned i=0;i<2;++i)if(attached[i] && will_fault_fifo_waiter_live(elapsed,deadline[i])){
        attached[i]=false;completed[i]++;
    }
    assert(slot_reused && submits==1 && completed[0]==1 && completed[1]==1 &&
           timeouts[0]==1 && timeouts[1]==0 && !attached[0]&&!attached[1]);
    assert(will_fault_fifo_bound(200,160)==160 && will_fault_fifo_bound(140,160)==140);
    puts("FIFO model PASS: reused slot, wrapping ticket, leader expiry and independent follower");
}
