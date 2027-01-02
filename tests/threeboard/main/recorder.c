/* Disposable, bounded, volatile recorder; writes no payloads, keys, or device addresses. */
#include "willos/short_trace.h"
#include "willos/flow_trace.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include <stdio.h>
#include <stdbool.h>
#include <stdatomic.h>
typedef struct {uint32_t ts,tx,a;uint8_t e,t;uint16_t pad;} event_t;
enum { CAP=6144, FLOW_CAP=128 };
static will_ft_event_t *flow;
static event_t *events;
static portMUX_TYPE mx=portMUX_INITIALIZER_UNLOCKED;
static atomic_bool armed;
static unsigned count,over;
uint32_t will_st_time(void){return (uint32_t)esp_timer_get_time();}
void will_st_record(unsigned e,unsigned t,uint32_t tx,uint32_t a,uint32_t ts){
 if(!atomic_load_explicit(&armed,memory_order_relaxed))return;
 portENTER_CRITICAL(&mx);
 if(atomic_load_explicit(&armed,memory_order_relaxed)){
   if(count<CAP)events[count++]=(event_t){.ts=ts,.tx=tx,.a=a,.e=e,.t=t};else ++over;
 }
 portEXIT_CRITICAL(&mx);
}
bool st_prepare(void){events=heap_caps_calloc(CAP,sizeof(*events),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);return events!=NULL;}
bool st_is_armed(void){return atomic_load_explicit(&armed,memory_order_relaxed);}
bool st_arm(void){
 if(!flow)flow=heap_caps_calloc(FLOW_CAP,sizeof(*flow),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 if(!flow||!will_ft_arm(flow,FLOW_CAP,NULL,0))return false;
 portENTER_CRITICAL(&mx);count=over=0;atomic_store(&armed,true);portEXIT_CRITICAL(&mx);
 return true;
}
void st_stop(void){portENTER_CRITICAL(&mx);atomic_store(&armed,false);portEXIT_CRITICAL(&mx);}
void st_dump(void){st_stop();
 bool stopped=will_ft_stop();
 will_ft_view_t fv={0};
 if(!stopped||!will_ft_view(false,&fv)){puts("ST FAIL flow stop");return;}
 for(unsigned i=0;i<fv.count;++i){const will_ft_event_t *e=&fv.records[i];
  printf("F %lu %u %u %u %u %lu %lu %lu\n",(unsigned long)e->us,e->event,e->type,e->peer,e->flags,(unsigned long)e->id,(unsigned long)e->seq,(unsigned long)e->aux);
 }
 printf("ST FLOW_END events=%lu overflow=%lu\n",(unsigned long)fv.count,(unsigned long)fv.dropped);
 for(unsigned i=0;i<count;++i){const event_t*v=&events[i];
 printf("R %lu %u %u %lu %lu\n",(unsigned long)v->ts,v->e,v->t,(unsigned long)v->tx,(unsigned long)v->a);
}printf("ST END events=%u overflow=%u\n",count,over);}

static atomic_uint modeflag;
static bool ready_short; /* only the WCP owner reads/writes this flag */
unsigned will_st_mode(void){return atomic_load(&modeflag);}
void will_st_set(unsigned x){atomic_store(&modeflag,x);}
void will_st_queue_short(void){if(will_st_mode()&2u)ready_short=true;}
int will_st_take_short(void){int v=ready_short;ready_short=false;return v&&(will_st_mode()&2u);}
