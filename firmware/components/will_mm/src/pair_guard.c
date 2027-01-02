#ifdef ESP_PLATFORM
/* Hardware fixture only: one allocated 4 KiB object, single core and worker.
 * Modes 0-3 use private canonical copy; modes 4-5 use original app VA as
 * the only canonical backing, with no aliases and no DMA pointer export. */
#include "sdkconfig.h"
#include "willos/mm/pair_guard.h"
#include "willos/mm/pma_range_model.h"
#include <stdio.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_mmu_map.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/csr.h"
#include "soc/soc.h"
#include "soc/ext_mem_defs.h"
#include "hal/mmu_ll.h"
#include <stdlib.h>
_Static_assert(CONFIG_MMU_PAGE_SIZE==16384,"requires hardware MMU16");
enum { SIZE=16384, SUB=4096, DENY=PMA_NAPOT|PMA_EN, RO=DENY|PMA_R, RW=RO|PMA_W };
static uint8_t *base;
static unsigned cap=SIZE,mode;
static will_pma_range_model_t model;
static DRAM_ATTR const unsigned slots[3]={7,12,13};
static const will_page_pool_t *bound;
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
static bool open; /* Legacy single-page experiment only. */
#endif
static TaskHandle_t owner_task;
static esp_paddr_t own_pa;
static unsigned granted,revoked,peak;
static unsigned snapshots,stage_writes,scrubs;
static inline unsigned enter(void) {
    unsigned old;
    asm volatile("csrrci %0, mstatus, 8":"=r"(old)::"memory");return old;
}
static inline void leave(unsigned old) {
    if(old&8) asm volatile("csrsi mstatus, 8":::"memory");
}
#define REG(N) case N: RV_WRITE_CSR(CSR_PMACFG(N),0); \
    if(RV_READ_CSR(CSR_PMACFG(N))) return false; \
    RV_WRITE_CSR(CSR_PMAADDR(N),addr); RV_WRITE_CSR(CSR_PMACFG(N),cfg); \
    return RV_READ_CSR(CSR_PMACFG(N))==cfg && (!cfg || RV_READ_CSR(CSR_PMAADDR(N))==addr)
static bool IRAM_ATTR set(unsigned n,uintptr_t base,unsigned size,unsigned cfg) {
    uint32_t addr=cfg?((base|(size/2-1))>>2):0;
    asm volatile("fence iorw,iorw":::"memory");
    switch(n) {REG(7);REG(12);REG(13);REG(14);default:return false;}
}
#undef REG
static inline void fence(void){asm volatile("fence iorw,iorw":::"memory");}
/* All callers are in an IRQ-disabled owner section. Read actual registers
 * before skipping any programming, rather than trusting only LRU metadata. */
static bool IRAM_ATTR wide_deny_ok(void){
 return RV_READ_CSR(CSR_PMACFG(14))==DENY &&
        RV_READ_CSR(CSR_PMAADDR(14))==(((uintptr_t)base|(cap/2-1))>>2);
}
static bool IRAM_ATTR slot_matches(unsigned i,will_pma_span_t span){
 uint32_t cfg=span.count?RW:0;
 uint32_t addr=span.count?((((uintptr_t)base+span.first*SUB)|(span.count*SUB/2-1))>>2):0;
 switch(i){
 case 0:return RV_READ_CSR(CSR_PMACFG(7))==cfg&&RV_READ_CSR(CSR_PMAADDR(7))==addr;
 case 1:return RV_READ_CSR(CSR_PMACFG(12))==cfg&&RV_READ_CSR(CSR_PMAADDR(12))==addr;
 case 2:return RV_READ_CSR(CSR_PMACFG(13))==cfg&&RV_READ_CSR(CSR_PMAADDR(13))==addr;
 default:return false;
 }
}
static void IRAM_ATTR drop_grants(void){
 for(unsigned i=0;i<3;i++)if(!set(slots[i],0,0,0))abort();
 model=(will_pma_range_model_t){0};fence();
}
static void IRAM_ATTR prepare_copy_slot(void){
 if(!wide_deny_ok())abort();
 if(!slot_matches(0,model.slots[0])){drop_grants();abort();}
 if(model.slots[0].count){
  if(!set(7,0,0,0))abort();
  model.slots[0]=(will_pma_span_t){0};
 }
 fence();
}

/* Public TLSF allocation may reject 1MiB alignment because its search
 * conservatively reserves size+alignment+header. Try a page-aligned payload
 * and temporarily steer its placement with an independently allocated pad.
 * No allocator metadata is read or modified; only a whole returned object
 * can become the backing. Failed attempts restore both allocations. */
static uint8_t *reserve_backing(unsigned bytes){
 const uint32_t caps=MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT;
 uint8_t *q=heap_caps_aligned_alloc(bytes,bytes,caps);
 if(q||bytes==SIZE)return q;
 q=heap_caps_aligned_alloc(SIZE,bytes,caps);
 if(!q){puts("PAIR CAP ALLOC low-align probe NULL");return NULL;}
 uintptr_t probe=(uintptr_t)q;
 if(!(probe%bytes)){printf("PAIR CAP ALLOC low-align direct va=%08lx\n",(unsigned long)probe);return q;}
 heap_caps_free(q);
 size_t delta=bytes-probe%bytes;
 printf("PAIR CAP ALLOC probe=%08lx delta=%u\n",(unsigned long)probe,(unsigned)delta);
 const size_t gaps[]={SIZE,128,32,2u*SIZE,4096,256};
 for(unsigned i=0;i<sizeof(gaps)/sizeof(gaps[0]);i++){
   if(delta<=gaps[i])continue;
   size_t len=delta-gaps[i];
   uint8_t *pad=heap_caps_aligned_alloc(SIZE,len,caps);
   if(!pad){printf("PAIR CAP TRY %u pad=%u NULL\n",i,(unsigned)len);continue;}
   uintptr_t pva=(uintptr_t)pad;
   q=heap_caps_aligned_alloc(SIZE,bytes,caps);
   uintptr_t qva=(uintptr_t)q;
   bool ok=q && !(qva%bytes);
   if(!ok&&q){heap_caps_free(q);q=NULL;}
   heap_caps_free(pad);
   printf("PAIR CAP TRY %u pad=%u pad_va=%08lx payload_va=%08lx aligned=%u\n",i,(unsigned)len,(unsigned long)pva,(unsigned long)qva,ok);
   if(ok)return q;
 }
 return NULL;
}
static uintptr_t prepare(unsigned bytes){
 if(base || (unsigned)mmu_ll_get_page_size(0)!=SIZE || SOC_MMU_ENTRY_NUM!=512 ||
 RV_READ_CSR(CSR_PMACFG(15))!=(PMA_NAPOT|PMA_L|PMA_EN|PMA_R|PMA_W|PMA_X) ||
 RV_READ_CSR(CSR_PMAADDR(15))!=((SOC_IROM_LOW|((SOC_IROM_HIGH-SOC_IROM_LOW)/2-1))>>2) ||
 RV_READ_CSR(CSR_PMACFG(7)) || RV_READ_CSR(CSR_PMACFG(12)) || RV_READ_CSR(CSR_PMACFG(13)) || RV_READ_CSR(CSR_PMACFG(14)) ||
 RV_READ_CSR(CSR_PMAADDR(7)) || RV_READ_CSR(CSR_PMAADDR(12)) || RV_READ_CSR(CSR_PMAADDR(13)) || RV_READ_CSR(CSR_PMAADDR(14)))return 0;
 unsigned free0=heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT),largest=heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 base=reserve_backing(bytes);
 if(!base){printf("PAIR CAP FAIL ALLOC need=%u free=%u largest=%u\n",bytes,free0,largest);return 0;}
 esp_paddr_t pa;mmu_target_t target;
 if(esp_mmu_vaddr_to_paddr(base,&pa,&target)!=ESP_OK ||
 target!=MMU_TARGET_PSRAM0 || pa%SIZE || (uintptr_t)base%bytes){if(base)heap_caps_free(base);base=NULL;printf("PAIR CAP FAIL VA/PA geometry need=%u free=%u largest=%u\n",bytes,free0,largest);return 0;}
 for(unsigned i=0;i<bytes;i+=SIZE){esp_paddr_t a,b;mmu_target_t t,u;
  if(!esp_ptr_external_ram(base+i)||!esp_ptr_external_ram(base+i+SIZE-1)||esp_mmu_vaddr_to_paddr(base+i,&a,&t)!=ESP_OK||esp_mmu_vaddr_to_paddr(base+i+SIZE-1,&b,&u)!=ESP_OK||t!=MMU_TARGET_PSRAM0||t!=u||a!=pa+i||b!=a+SIZE-1){heap_caps_free(base);base=NULL;puts("PAIR CAP FAIL discontinuous MMU");return 0;}
 }
 cap=bytes;
 own_pa=pa;
 unsigned s=enter();bool ok=set(14,(uintptr_t)base,cap,DENY);fence();leave(s);if(!ok)abort();
 printf("PAIR CAP va=%08lx pa=%08lx bytes=%u mmu=%u pages=%u contiguous=1 free=%u largest=%u after=%u\n",(unsigned long)base,(unsigned long)pa,bytes,SIZE,bytes/SIZE,free0,largest,(unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
 return (uintptr_t)base;
}
uintptr_t will_pair_guard_prepare(void){
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
 return prepare(SIZE);
#else
 return 0;
#endif
}
uintptr_t will_pair_guard_prepare_range(void){if(base)return 0;mode=6;return prepare(256u*SUB);}
/* Roll back only an unbound reservation owned by this backend; no data page
 * could have been allocated. Never touch the other application grant slots. */
bool will_pair_guard_cancel_prepare(void){
 if(!base)return true;
 if(bound)return false;
 unsigned irq=enter();
 if(RV_READ_CSR(CSR_PMACFG(14))!=DENY ||
    RV_READ_CSR(CSR_PMAADDR(14))!=(((uintptr_t)base|(cap/2-1))>>2) ||
    !set(14,0,0,0))abort();
 fence();leave(irq);
 heap_caps_free(base);base=NULL;cap=SIZE;mode=0;own_pa=0;
 return true;
}
bool will_pair_guard_range_prepared(void){return base && cap==256u*SUB && mode==6;}
bool will_pair_guard_range(const will_page_pool_t *p){return p&&p==bound&&will_pair_guard_range_prepared();}
bool will_pair_guard_bind(will_page_pool_t *p){if(!base || !p)return false;if(bound)return bound==p&&owner_task==xTaskGetCurrentTaskHandle();bound=p;owner_task=xTaskGetCurrentTaskHandle();return owner_task!=NULL;}
bool will_pair_guard_bound(const will_page_pool_t *p){return p && p==bound;}
void *will_pair_guard_addr(const will_page_pool_t *p,unsigned page){return will_pair_guard_bound(p) && page<cap/SUB && (mode==6 || page==0) ? base+page*SUB : NULL;}
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
static bool IRAM_ATTR legacy_copy(will_page_pool_t *p,unsigned page,uint8_t *store,bool grant){
 if(!will_pair_guard_bound(p) || page!=0 || !store)return false;
 if(open==grant)return true;
 unsigned s=enter(),t0;asm volatile("rdcycle %0":"=r"(t0));
 bool ok=set(7,(uintptr_t)base,SUB,grant?RW:RO);
 if(ok){fence();volatile uint32_t *a=(volatile uint32_t *)base;uint32_t *b=(uint32_t *)store;
 for(unsigned i=0;i<SUB/4;++i){if(grant)a[i]=b[i];else b[i]=a[i];}fence();}
 if(!grant || !ok){if(!set(7,0,0,0))abort();fence();}
 if(ok){open=grant;if(grant)++granted;else ++revoked;}
 unsigned t1;asm volatile("rdcycle %0":"=r"(t1));if(t1-t0>peak)peak=t1-t0;leave(s);return ok;
}
static uint32_t burst[64]; /* owner-only internal BSS, never application-shared */
#endif
unsigned will_pair_guard_get_mode(void){return mode;}
bool will_pair_guard_mode(unsigned v){
#ifndef CONFIG_WILL_TEST_DUAL_GUARD
 if(v!=6)return false;
#endif
 if(v>6 || bound || (v==6)!=will_pair_guard_range_prepared())return false;
 mode=v;
 return true;
}
/* Candidate 1: protect the page between each 256-byte copy slice. IRQs
 * and worker scheduling may proceed only while application mapping is
 * denied. Candidate 2: use an internal bounce for burst PSRAM reads then
 * burst writes to reduce serialized cache-data bus direction changes. */
static unsigned begin(void){unsigned t;asm volatile("rdcycle %0":"=r"(t));return t;}
static void end(unsigned s,unsigned t){unsigned v=begin()-t;if(v>peak)peak=v;leave(s);}
bool will_pair_guard_single(const will_page_pool_t *p){return mode>=4 && will_pair_guard_bound(p);}
static bool disjoint(const void *q,size_t n){
 if(!q)return true; /* null means scrub only */
 uintptr_t a=(uintptr_t)base,b=(uintptr_t)q;
 if(!n || b>UINTPTR_MAX-n || !(b+n<=a || b>=a+cap))return false;
 if(esp_ptr_internal(q) && esp_ptr_internal((void*)(b+n-1)))return true;
 /* Private driver-owned ordinary PSRAM, not an unregistered alias. Prove
  * every covered hardware-page interval is disjoint from own physical slot. */
 for(unsigned off=0;off<n;){
    uintptr_t va=b+off;
    unsigned step=SIZE-(va%SIZE);if(step>n-off)step=n-off;
    if(!esp_ptr_external_ram((void*)va)||!esp_ptr_external_ram((void*)(va+step-1)))return false;
    esp_paddr_t lo,hi;mmu_target_t t1,t2;
    if(esp_mmu_vaddr_to_paddr((void*)va,&lo,&t1)!=ESP_OK||
       esp_mmu_vaddr_to_paddr((void*)(va+step-1),&hi,&t2)!=ESP_OK||t1!=MMU_TARGET_PSRAM0||
       t1!=t2||hi!=lo+step-1||!(hi<own_pa||lo>=own_pa+cap))return false;
    off+=step;
 }
 return true;
}
bool will_pair_guard_private_buffer(const will_page_pool_t *p,const void *buffer,size_t n){
 return will_pair_guard_range(p)&&buffer&&n&&n<=SUB&&disjoint(buffer,n);
}
static inline bool page_granted(unsigned page){
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
 if(mode!=6)return open;
#endif
 return will_pma_span_find(&model,page)>=0;
}
/* Caller is owner; no networking, CRC, allocation, logging or callbacks in
 * IRQ-disabled chunks. Null private_buffer is permitted only for scrub. */
bool IRAM_ATTR will_pair_guard_single_bytes(will_page_pool_t *p,unsigned page,void *private_buffer,bool write){
 if(!will_pair_guard_single(p)||!will_pair_guard_addr(p,page)||page_granted(page)||xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task||!disjoint(private_buffer,SUB)||
    (!write&&!private_buffer)) return false;
 uint8_t *buf=private_buffer;
 uintptr_t addr=(uintptr_t)base+page*SUB;
 if(mode==6){unsigned s=enter(),t=begin();prepare_copy_slot();end(s,t);}
 for(unsigned off=0;off<SUB;off+=256){
    unsigned s=enter(),t=begin();
    if(!set(7,addr,SUB,write?RW:RO)){if(!set(7,0,0,0))abort();fence();end(s,t);return false;}
    fence();
    volatile uint32_t *a=(volatile uint32_t *)(addr+off);
    for(unsigned i=0;i<64;i++){
       unsigned j=off+4*i;
       typedef uint32_t word_alias __attribute__((may_alias));
       if(buf && !((uintptr_t)buf&3u)){
           if(write)a[i]=((const word_alias*)buf)[j/4];
           else ((word_alias*)buf)[j/4]=a[i];
       }else if(write){
           uint32_t v=buf?((uint32_t)buf[j]|((uint32_t)buf[j+1]<<8)|((uint32_t)buf[j+2]<<16)|((uint32_t)buf[j+3]<<24)):0;
           a[i]=v;
       }else{
           uint32_t v=a[i];buf[j]=(uint8_t)v;buf[j+1]=(uint8_t)(v>>8);buf[j+2]=(uint8_t)(v>>16);buf[j+3]=(uint8_t)(v>>24);
       }
    }
    fence();if(!set(7,0,0,0))abort();fence();end(s,t);
 }
 if(!write)++snapshots;else if(buf)++stage_writes;else ++scrubs;
 return true;
}
/* Scoped local copy of a live page. WDSM must authenticate holder and
 * exclude every active application scope before entry. */
bool IRAM_ATTR will_pair_guard_copy_live(will_page_pool_t *p,unsigned page,uint32_t offset,void *private_buffer,size_t n,bool write){
 if(!will_pair_guard_range(p)||page>=256||!private_buffer||!n||offset>SUB||n>SUB-offset||xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task||!disjoint(private_buffer,n)||
 !will_page_pool_test(&p->allocated,page)||!will_page_pool_test(&p->valid,page))return false;
 if(!will_pair_guard_copy(p,page,will_pair_guard_addr(p,page),false))return false;
 uintptr_t addr=(uintptr_t)base+page*SUB;
 unsigned irq=enter(),t=begin();prepare_copy_slot();end(irq,t);
 uint8_t *buf=private_buffer;
 for(size_t off=0;off<n;){size_t step=n-off;if(step>256)step=256;
  irq=enter();t=begin();if(!set(7,addr,SUB,write?RW:RO)){if(!set(7,0,0,0))abort();fence();end(irq,t);if(write&&off)abort();return false;}
  fence();volatile uint8_t *v=(volatile uint8_t *)(addr+offset+off);
  for(size_t i=0;i<step;i++){if(write)v[i]=buf[off+i];else buf[off+i]=v[i];}
  fence();if(!set(7,0,0,0))abort();fence();end(irq,t);off+=step;
 }
 return true;
}
void will_pair_guard_sample_single(unsigned *a,unsigned *b,unsigned *c){
 unsigned s=enter();*a=snapshots;*b=stage_writes;*c=scrubs;leave(s);
}
/* Apply a new model only with interrupts disabled; baseline DENY stays
 * installed while application grants are withdrawn and rebuilt. */
static bool IRAM_ATTR apply_model(const will_pma_range_model_t *next){
 if(!wide_deny_ok())abort();
 for(unsigned i=0;i<3;i++)if(!slot_matches(i,model.slots[i])){
  drop_grants();return false;
 }
 unsigned changed=will_pma_span_changed(&model,next);
 /* Withdraw ALL changed old grants before installing any new grant, even
  * when merging/splitting spans across CSR indices of different priority. */
 for(unsigned i=0;i<3;i++)if((changed&(1u<<i))&&model.slots[i].count)
  if(!set(slots[i],0,0,0))abort();
 fence();
 for(unsigned i=0;i<3;i++){
  will_pma_span_t g=next->slots[i];
  if((changed&(1u<<i))&&g.count&&!set(slots[i],(uintptr_t)base+g.first*SUB,g.count*SUB,RW)){
   drop_grants();return false;
  }
 }
 model=*next;fence();return true;
}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
/* Called only by the single-core context switch hook with MIE off.
 * Owner/ordinary tasks have no persistent grants. Validate shadow spans
 * against the owner-maintained internal authority before installing them; a revoked
 * or invalid page must never be reachable through a suspended task. */
bool IRAM_ATTR will_pair_guard_switch_scope(const will_pma_range_model_t *shadow,const uint32_t authorized[8],bool *changed){
    if(!changed)return false;
    *changed=false;
    if(mode!=6 || !base || !bound)return shadow==NULL;
    if(RV_READ_CSR(mstatus)&8u)return false;
    will_pma_range_model_t next={0};
    if(shadow){
        next=*shadow;
        if(!authorized || !will_pma_span_filter_valid(&next,authorized))return false;
    }
    *changed=will_pma_span_changed(&model,&next)!=0;
    return apply_model(&next);
}
extern void will_fault_revoke_grants(unsigned page);
#endif
bool will_pair_guard_range_sample(unsigned first[3],unsigned count[3],bool *wide_deny){
 if(!first||!count||!wide_deny||!will_pair_guard_range_prepared())return false;
 unsigned irq=enter();bool ok=true;*wide_deny=RV_READ_CSR(CSR_PMACFG(14))==DENY&&RV_READ_CSR(CSR_PMAADDR(14))==(((uintptr_t)base|(cap/2-1))>>2);
 uint32_t cfg[3]={RV_READ_CSR(CSR_PMACFG(7)),RV_READ_CSR(CSR_PMACFG(12)),RV_READ_CSR(CSR_PMACFG(13))};
 uint32_t adr[3]={RV_READ_CSR(CSR_PMAADDR(7)),RV_READ_CSR(CSR_PMAADDR(12)),RV_READ_CSR(CSR_PMAADDR(13))};
 for(unsigned i=0;i<3;i++){first[i]=model.slots[i].first;count[i]=model.slots[i].count;uint32_t a=count[i]?((((uintptr_t)base+first[i]*SUB)|(count[i]*SUB/2-1))>>2):0;ok=ok&&cfg[i]==(count[i]?RW:0)&&adr[i]==a;}
 leave(irq);return ok&&*wide_deny;
}
bool will_pair_guard_end_scope(will_page_pool_t *p){
 if(!will_pair_guard_range(p)||xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task)return false;
 unsigned s=enter(),t=begin();will_pma_range_model_t empty={0};bool ok=apply_model(&empty);end(s,t);return ok;
}
bool IRAM_ATTR will_pair_guard_copy(will_page_pool_t *p,unsigned page,uint8_t *store,bool grant){
 if(mode==6){
  if(!will_pair_guard_range(p)||store!=will_pair_guard_addr(p,page)||!store||xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task)return false;
  if(grant&&!will_page_pool_test(&p->valid,page))return false;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
  /* Revoke every parked worker's shadow before the owner can invalidate
   * or reuse this page. A transient hardware grant is owner-only. */
  if(!grant)will_fault_revoke_grants(page);
#endif
  will_pma_range_model_t next=model;
  /* New grant may only be authorized by owner after local validity; an
   * existing span may never survive an invalid member. */
  for(unsigned i=0;i<3;i++){will_pma_span_t a=next.slots[i];for(unsigned j=0;j<a.count;j++)if(!will_page_pool_test(&p->valid,a.first+j)){next.slots[i]=(will_pma_span_t){0};break;}}
  if(grant){if(!will_pma_span_grant(&next,page))return false;}else will_pma_span_revoke(&next,page);
  unsigned s=enter(),t=begin();bool ok=apply_model(&next);if(ok){if(grant)++granted;else ++revoked;}end(s,t);return ok;
 }
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
 if(!mode)return legacy_copy(p,page,store,grant);
 if(!will_pair_guard_bound(p) || page!=0 || !store)return false;
 if(mode>=4 && (xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task))return false;
 if(open==grant)return true;
 if(mode>=4){
   if(store!=base)return false;
   unsigned s=enter(),t=begin();
   bool ok=set(7,grant?(uintptr_t)base:0,grant?SUB:0,grant?RW:0);
   if(!ok){if(!set(7,0,0,0))abort();fence();end(s,t);return false;}
   fence();open=grant;if(grant)++granted;else ++revoked;end(s,t);return true;
 }
 unsigned s=enter(),t=begin();
 if(!set(7,0,0,0)){end(s,t);abort();}
 fence();open=false;end(s,t);
 for(unsigned off=0;off<SUB/4;off+=64){
  s=enter();t=begin();
  if(!set(7,(uintptr_t)base,SUB,grant?RW:RO)){end(s,t);abort();}
  fence();
  volatile uint32_t *a=(volatile uint32_t *)base+off;
  uint32_t *b=(uint32_t *)store+off;
  if(mode>=2){
   if(grant){for(unsigned i=0;i<64;++i)burst[i]=b[i];fence();for(unsigned i=0;i<64;++i)a[i]=burst[i];}
   else{for(unsigned i=0;i<64;++i)burst[i]=a[i];fence();for(unsigned i=0;i<64;++i)b[i]=burst[i];}
  }else{for(unsigned i=0;i<64;++i){if(grant)a[i]=b[i];else b[i]=a[i];}}
  fence();if(!set(7,0,0,0))abort();fence();end(s,t);
 }
 s=enter();t=begin();
 if(grant){if(!set(7,(uintptr_t)base,SUB,RW))abort();fence();open=true;++granted;}
 else{++revoked;}
 end(s,t);return true;
#else
 return false; /* Production: only mode6 can authorize a page. */
#endif
}
void will_pair_guard_close(will_page_pool_t *p){if(!will_pair_guard_bound(p))return;unsigned s=enter();
 if(!set(7,0,0,0)||!set(12,0,0,0)||!set(13,0,0,0)||!set(14,0,0,0)) { abort(); }
 fence();model=(will_pma_range_model_t){0};bound=NULL;
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
 open=false;
#endif
 leave(s);
 heap_caps_free(base);base=NULL;cap=SIZE;mode=0;}
void will_pair_guard_sample(unsigned *a,unsigned *b,unsigned *c,bool *d){unsigned s=enter();*a=granted;*b=revoked;*c=peak;*d=(model.slots[0].count||model.slots[1].count||model.slots[2].count);
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
 if(mode!=6)*d=open;
#endif
 leave(s);}

#endif /* ESP_PLATFORM; host CMake globs component sources */
