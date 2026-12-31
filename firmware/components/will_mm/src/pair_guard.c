#ifdef ESP_PLATFORM
/* Hardware fixture only: one allocated 4 KiB object, single core and worker.
 * Modes 0-3 use private canonical copy; modes 4-5 use original app VA as
 * the only canonical backing, with no aliases and no DMA pointer export. */
#include "sdkconfig.h"
#include "willos/mm/pair_guard.h"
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
static const will_page_pool_t *bound;
static bool open;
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
uintptr_t will_pair_guard_prepare(void){
 if(base || (unsigned)mmu_ll_get_page_size(0)!=SIZE || SOC_MMU_ENTRY_NUM!=512 ||
 RV_READ_CSR(CSR_PMACFG(15))!=(PMA_NAPOT|PMA_L|PMA_EN|PMA_R|PMA_W|PMA_X) ||
 RV_READ_CSR(CSR_PMAADDR(15))!=((SOC_IROM_LOW|((SOC_IROM_HIGH-SOC_IROM_LOW)/2-1))>>2) ||
 RV_READ_CSR(CSR_PMACFG(7)) || RV_READ_CSR(CSR_PMACFG(12)) || RV_READ_CSR(CSR_PMACFG(13)) || RV_READ_CSR(CSR_PMACFG(14)) ||
 RV_READ_CSR(CSR_PMAADDR(7)) || RV_READ_CSR(CSR_PMAADDR(12)) || RV_READ_CSR(CSR_PMAADDR(13)) || RV_READ_CSR(CSR_PMAADDR(14)))return 0;
 base=heap_caps_aligned_alloc(SIZE,SIZE,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 esp_paddr_t pa;mmu_target_t target;
 if(!base || esp_mmu_vaddr_to_paddr(base,&pa,&target)!=ESP_OK ||
 target!=MMU_TARGET_PSRAM0 || pa%SIZE || (uintptr_t)base%SIZE){if(base)heap_caps_free(base);base=NULL;return 0;}
 own_pa=pa;
 unsigned s=enter();bool ok=set(14,(uintptr_t)base,SIZE,DENY);fence();leave(s);if(!ok)abort();
 return (uintptr_t)base;
}
bool will_pair_guard_bind(will_page_pool_t *p){if(!base || !p || bound)return false;bound=p;owner_task=xTaskGetCurrentTaskHandle();return owner_task!=NULL;}
bool will_pair_guard_bound(const will_page_pool_t *p){return p && p==bound;}
void *will_pair_guard_addr(const will_page_pool_t *p,unsigned page){return will_pair_guard_bound(p) && page==0 ? base : NULL;}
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
static unsigned mode;
unsigned will_pair_guard_get_mode(void){return mode;}
static uint32_t burst[64]; /* owner-only internal BSS, never application-shared */
bool will_pair_guard_mode(unsigned v){if(v>5 || bound)return false;mode=v;return true;}
/* Candidate 1: protect the page between each 256-byte copy slice. IRQs
 * and worker scheduling may proceed only while application mapping is
 * denied. Candidate 2: use an internal bounce for burst PSRAM reads then
 * burst writes to reduce serialized cache-data bus direction changes. */
static unsigned begin(void){unsigned t;asm volatile("rdcycle %0":"=r"(t));return t;}
static void end(unsigned s,unsigned t){unsigned v=begin()-t;if(v>peak)peak=v;leave(s);}
bool will_pair_guard_single(const will_page_pool_t *p){return mode>=4 && will_pair_guard_bound(p);}
static bool disjoint(const void *q){
 if(!q)return true; /* null means scrub only */
 uintptr_t a=(uintptr_t)base,b=(uintptr_t)q;
 if(b>UINTPTR_MAX-SUB || !(b+SUB<=a || b>=a+SIZE))return false;
 if(esp_ptr_internal(q) && esp_ptr_internal((void*)(b+SUB-1)))return true;
 /* Private driver-owned ordinary PSRAM, not an unregistered alias. Prove
  * every covered hardware-page interval is disjoint from own physical slot. */
 for(unsigned off=0;off<SUB;){
    uintptr_t va=b+off;
    unsigned n=SIZE-(va%SIZE);if(n>SUB-off)n=SUB-off;
    if(!esp_ptr_external_ram((void*)va)||!esp_ptr_external_ram((void*)(va+n-1)))return false;
    esp_paddr_t lo,hi;mmu_target_t t1,t2;
    if(esp_mmu_vaddr_to_paddr((void*)va,&lo,&t1)!=ESP_OK||
       esp_mmu_vaddr_to_paddr((void*)(va+n-1),&hi,&t2)!=ESP_OK||t1!=MMU_TARGET_PSRAM0||
       t1!=t2||hi!=lo+n-1||!(hi<own_pa||lo>=own_pa+SIZE))return false;
    off+=n;
 }
 return true;
}
/* Caller is owner; no networking, CRC, allocation, logging or callbacks in
 * IRQ-disabled chunks. Null private_buffer is permitted only for scrub. */
bool IRAM_ATTR will_pair_guard_single_bytes(will_page_pool_t *p,unsigned page,void *private_buffer,bool write){
 if(!will_pair_guard_single(p)||page!=0||open||xPortInIsrContext()||xTaskGetCurrentTaskHandle()!=owner_task||!disjoint(private_buffer)||
    (!write&&!private_buffer)) return false;
 uint8_t *buf=private_buffer;
 for(unsigned off=0;off<SUB;off+=256){
    unsigned s=enter(),t=begin();
    if(!set(7,(uintptr_t)base,SUB,write?RW:RO)){if(!set(7,0,0,0))abort();fence();end(s,t);return false;}
    fence();
    volatile uint32_t *a=(volatile uint32_t *)(base+off);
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
void will_pair_guard_sample_single(unsigned *a,unsigned *b,unsigned *c){
 unsigned s=enter();*a=snapshots;*b=stage_writes;*c=scrubs;leave(s);
}
bool IRAM_ATTR will_pair_guard_copy(will_page_pool_t *p,unsigned page,uint8_t *store,bool grant){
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
}
void will_pair_guard_close(will_page_pool_t *p){if(!will_pair_guard_bound(p))return;unsigned s=enter();
 if(!set(7,0,0,0)||!set(14,0,0,0)) { abort(); }
 fence();bound=NULL;open=false;leave(s);
 heap_caps_free(base);base=NULL;}
void will_pair_guard_sample(unsigned *a,unsigned *b,unsigned *c,bool *d){unsigned s=enter();*a=granted;*b=revoked;*c=peak;*d=open;leave(s);}

#endif /* ESP_PLATFORM; host CMake globs component sources */
