#include "willos/flow_trace.h"
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define FT_IRAM IRAM_ATTR
#define FT_DRAM DRAM_ATTR
#else
#include <time.h>
#define FT_IRAM
#define FT_DRAM
#endif
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"trace fault primitives must be lock-free");
#define ARMED UINT32_C(0x80000000)
typedef struct {
 will_ft_event_t *records;
 uint32_t cap;
 atomic_uint used,dropped;
} ring_t;
/* No default allocation; only small metadata is linked if an instrumented
 * client uses the interface. Separate internal fault ring is never PSRAM. */
static FT_DRAM ring_t rings[2];
static FT_DRAM atomic_uint gate, fault_seq, trace_epoch;
static FT_DRAM uint32_t arm_started;
bool FT_IRAM will_ft_enabled(void){
 return (atomic_load_explicit(&gate,memory_order_relaxed)&ARMED)!=0;
}
uint32_t FT_IRAM will_ft_epoch(void){
 /* Read the epoch before enabled; if stop and another arm intervene,
  * we may obtain an old epoch, but a writer under the new gate rejects it. */
 unsigned e=atomic_load_explicit(&trace_epoch,memory_order_acquire);
 return will_ft_enabled()?e:0;
}
uint32_t FT_IRAM will_ft_time(void){
#ifdef ESP_PLATFORM
 return (uint32_t)esp_timer_get_time();
#else
 struct timespec t;
 if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
 return (uint32_t)((uint64_t)t.tv_sec*1000000u+t.tv_nsec/1000u);
#endif
}
uint32_t FT_IRAM will_ft_next_fault(void){
 if(!will_ft_enabled())return 0;
 unsigned v=atomic_fetch_add_explicit(&fault_seq,1,memory_order_relaxed)+1;
 return v?v:atomic_fetch_add_explicit(&fault_seq,1,memory_order_relaxed)+1;
}
static bool valid_ring(will_ft_event_t *r,uint32_t cap,bool fault){
 if(!cap)return r==NULL;
 /* The in-flight fetch-add reservations can only overrun the bounded
  * cap by a finite number of admitted writers. Never approach wrap. */
 if(cap>UINT16_MAX)return false;
 uintptr_t p=(uintptr_t)r;
 if(!r || p%_Alignof(will_ft_event_t) ||
    cap>(UINTPTR_MAX-p)/sizeof(*r))return false;
#ifdef ESP_PLATFORM
 if(fault){
#ifndef CONFIG_ESP_TIMER_IN_IRAM
  return false;
#else
  if(!esp_ptr_in_dram(r)||!esp_ptr_in_dram((void *)(p+cap*sizeof(*r)-1)))return false;
#endif
 }
#else
 (void)fault;
#endif
 return true;
}
bool will_ft_arm(will_ft_event_t *task,uint32_t task_cap,
                 will_ft_event_t *fault,uint32_t fault_cap){
 if(atomic_load_explicit(&gate,memory_order_acquire) ||
    (!task_cap&&!fault_cap) || !valid_ring(task,task_cap,false) ||
    !valid_ring(fault,fault_cap,true))return false;
 if(task_cap&&fault_cap){
  uintptr_t a=(uintptr_t)task,b=(uintptr_t)fault;
  if(a<b+fault_cap*sizeof(*fault)&&b<a+task_cap*sizeof(*task))return false;
 }
 rings[0].records=task;rings[0].cap=task_cap;
 rings[1].records=fault;rings[1].cap=fault_cap;
 for(unsigned i=0;i<2;++i){
  atomic_store_explicit(&rings[i].used,0,memory_order_relaxed);
  atomic_store_explicit(&rings[i].dropped,0,memory_order_relaxed);
 }
 arm_started=will_ft_time();
 unsigned epoch=atomic_load_explicit(&trace_epoch,memory_order_relaxed)+1;
 atomic_store_explicit(&trace_epoch,epoch?epoch:1,memory_order_release);
 atomic_store_explicit(&gate,ARMED,memory_order_release);
 return true;
}
bool will_ft_stop(void){
 /* Drop arm bit without waiting on an interrupted writer. */
 unsigned v=atomic_fetch_and_explicit(&gate,~ARMED,memory_order_acq_rel);
 return !(v&~ARMED);
}
bool will_ft_view(bool fault,will_ft_view_t *out){
 if(!out || atomic_load_explicit(&gate,memory_order_acquire))return false;
 ring_t *r=&rings[fault?1:0];
 unsigned used=atomic_load_explicit(&r->used,memory_order_relaxed);
 *out=(will_ft_view_t){r->records,used<r->cap?used:r->cap,
   atomic_load_explicit(&r->dropped,memory_order_relaxed)};
 return true;
}
void FT_IRAM will_ft_record(uint32_t epoch,bool fault,bool stamped,uint32_t us,uint8_t event,
                    uint8_t type,uint8_t peer,uint8_t flags,uint32_t id,
                    uint32_t seq,uint32_t aux){
 /* Recheck admission and hold a writer ref across writes. Slot allocation
  * is a single fetch-add (RV32 AMOADD), with no LR/SC retry loop. No lock,
  * no allocation, no logging. */
 if(!will_ft_enabled())return;
 unsigned v=atomic_fetch_add_explicit(&gate,1,memory_order_acquire);
 if((v&ARMED) && epoch==atomic_load_explicit(&trace_epoch,memory_order_relaxed) &&
    (!stamped||(uint32_t)(us-arm_started)<ARMED)){
  /* RX may be timestamped in the preceding window while queued. Exclude
   * timestamps before arm rather than attribute them to this measurement.
   * Windows must be shorter than half the 32-bit microsecond range. */
  ring_t *r=&rings[fault?1:0];
  unsigned slot=atomic_load_explicit(&r->used,memory_order_relaxed);
  if(slot<r->cap)
   slot=atomic_fetch_add_explicit(&r->used,1,memory_order_relaxed);
  if(slot<r->cap){
   will_ft_event_t *e=r->records+slot;
   e->us=stamped?us:will_ft_time();
   e->id=id;e->seq=seq;e->aux=aux;
   e->event=event;e->type=type;e->peer=peer;e->flags=flags;
  }else if(r->cap){
   atomic_fetch_add_explicit(&r->dropped,1,memory_order_relaxed);
  }
 }
 atomic_fetch_sub_explicit(&gate,1,memory_order_release);
}
bool will_ft_cpu_sample(will_ft_cpu_snapshot_t *out){
 if(!out)return false;
 memset(out,0,sizeof(*out));
#if defined(ESP_PLATFORM) && configUSE_TRACE_FACILITY && configGENERATE_RUN_TIME_STATS && \
 defined(CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER) && \
 defined(CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64) && configNUMBER_OF_CORES==1
 if(xPortInIsrContext())return false;
 TaskStatus_t rows[WILL_FT_CPU_TASKS];
 configRUN_TIME_COUNTER_TYPE total=0;
 /* Keep names/handles live between enumeration and copying. Scheduler pause
  * is a diagnostic-only boundary; no UART, owner callback, or ISR here. */
 vTaskSuspendAll();
 UBaseType_t n=uxTaskGetSystemState(rows,WILL_FT_CPU_TASKS,&total);
 if(!n||n>WILL_FT_CPU_TASKS){xTaskResumeAll();return false;}
 const TaskHandle_t idle=xTaskGetIdleTaskHandle();
 uint64_t sum=0;
 bool idle_found=false;
 for(unsigned i=0;i<n;++i){
  will_ft_cpu_task_t *to=out->tasks+i;
  to->id=(uint32_t)rows[i].xTaskNumber;
  to->runtime_us=rows[i].ulRunTimeCounter;
  for(unsigned j=0;j+1<sizeof(to->name)&&rows[i].pcTaskName[j];++j)
   to->name[j]=rows[i].pcTaskName[j];
  if(rows[i].xHandle==idle){out->idle_us=to->runtime_us;idle_found=true;}
  sum+=to->runtime_us;
 }
 out->count=n;out->total_us=total;
 out->other_us=sum<=total?total-sum:0;
 out->complete=idle_found&&sum<=total;
 xTaskResumeAll();
 return out->complete;
#else
 return false;
#endif
}
