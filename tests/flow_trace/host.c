#include "willos/flow_trace.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
static will_ft_event_t task[32], fault[4];
static uint32_t stamp_base;
static void* worker(void *x){
 const uint32_t base=(uint32_t)(uintptr_t)x;
 for(unsigned i=0;i<100;++i)
  WFT_AT(WFT_TX_QUEUE,1,2,3,base+i,base+i+1,base+i+2,stamp_base+base+i+3);
 return NULL;
}
int main(void){
 will_ft_view_t v={0};
 will_ft_cpu_snapshot_t cpu;
 assert(!will_ft_enabled() && !will_ft_next_fault());
 assert(!will_ft_cpu_sample(&cpu) && !cpu.complete);
 assert(!will_ft_arm(task,32,task+2,4));
 assert(!will_ft_arm(task,0,fault,4));
 assert(!will_ft_arm(NULL,0,NULL,0));
 assert(will_ft_arm(task,32,fault,4));
 assert(will_ft_enabled() && !will_ft_view(false,&v));
 assert(!will_ft_arm(task,32,fault,4));
 uint32_t id=will_ft_next_fault();
 assert(id && will_ft_next_fault()!=id);
 stamp_base=will_ft_time();
 WFT_AT(WFT_TX_SUBMIT,1,2,3,11,12,13,stamp_base+14);
 WFT_FAULT(WFT_FAULT_ENTER,5,0,1,id,111,222);
 WFT_FAULT(WFT_FAULT_RESUME,11,0,0,id,111,0);
 WFT_FAULT(WFT_CODE_ENTER,2,0,0,17,1,0);
 WFT_FAULT(WFT_CODE_RESUME,11,0,0,17,1,0);
 WFT_FAULT(WFT_FAULT_ENTER,7,0,0,id,112,222);
 pthread_t a,b;
 assert(!pthread_create(&a,NULL,worker,(void *)(uintptr_t)1000));
 assert(!pthread_create(&b,NULL,worker,(void *)(uintptr_t)3000));
 assert(!pthread_join(a,NULL)&&!pthread_join(b,NULL));
 uint32_t old_epoch=will_ft_epoch();
 assert(will_ft_stop());
 assert(will_ft_view(false,&v));
 assert(v.records==task && v.count<=32 && v.count+v.dropped==201);
 assert(task[0].event==WFT_TX_SUBMIT&&task[0].us==stamp_base+14&&task[0].id==11&&task[0].peer==2);
 for(unsigned i=1;i<v.count;++i){
  assert(task[i].event==WFT_TX_QUEUE&&task[i].seq==task[i].id+1&&task[i].aux==task[i].id+2&&task[i].us==stamp_base+task[i].id+3);
 }
 assert(will_ft_view(true,&v)&&v.records==fault&&v.count==4&&v.dropped==1);
 assert(fault[0].id==id&&fault[1].id==id&&fault[1].event==WFT_FAULT_RESUME);
 WFT_EVENT(WFT_TX_QUEUE,0,0,0,0,0,0);
 assert(will_ft_view(false,&v)&&v.count+v.dropped==201);
 assert(will_ft_arm(task,2,NULL,0));
 assert(will_ft_epoch()!=old_epoch);
 /* A producer that obtained the old arm token before preemption is
  * not allowed to write the rearmed ring, even with a fresh timestamp. */
 will_ft_record(old_epoch,false,false,0,WFT_TX_QUEUE,0,0,0,99,99,99);
 /* Delayed RX observations from before this arm are out of sample. */
 WFT_AT(WFT_RX_CALLBACK,0,0,0,1,2,3,stamp_base-1000000u);
 assert(will_ft_stop()&&will_ft_view(false,&v)&&!v.count&&!v.dropped);
 puts("FLOW_TRACE_HOST PASS bounded buffers, overflow, same-record coherence, stop/rearm, unsupported host CPU");
 return 0;
}
