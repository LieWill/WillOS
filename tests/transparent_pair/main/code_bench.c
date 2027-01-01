/* Single application worker. The sole runtime owner services actual encrypted
 * WCP pulls and WDSM; code and data fault trampolines never block in ISR.
 * Scratch ranges are independently blank-checked and sealed after one test. */
#include "code_bench.h"
#include "willos/runtime/transport.h"
#include "willos/net/wcp_espnow.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/elf.h"
#include "willos/mm/pair_guard.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
extern const uint8_t page1[] asm("_binary_page_1_bin_start");
extern const uint8_t page2[] asm("_binary_page_2_bin_start");
enum { PAYLOAD=16252, PAGE=16384, CODE_BYTES=2*PAYLOAD, BATCH=4096 };
static const will_runtime_code_t provider_images[2]={{1,page1,PAYLOAD},{2,page2,PAYLOAD}};
static uint64_t served_requests,served_bytes,served_bad,served_chunks[2][4];
static unsigned pull_calls,pull_bytes,pull_errors;
static unsigned consumed;
typedef struct {will_wcp_stats_t wcp;will_wcp_espnow_diag_t radio;will_runtime_owner_stats_t owner;
    uint64_t served_requests,served_bytes,served_bad,chunks[2][4];bool ok;} sample_t;
static StaticSemaphore_t event_storage;
static SemaphoreHandle_t event;
static sample_t sampled;
const will_runtime_code_t *will_kernel_code_images(unsigned *count){if(count)*count=2;return provider_images;}
static void observed(void *ctx,uint8_t peer,const will_code_page_t *p,unsigned off,unsigned n){
 (void)ctx;served_requests++;served_bytes+=n;
 if(peer!=2||!p||p->unit.provider!=1||p->unit.id<1||p->unit.id>2||
    off>=PAYLOAD||off%BATCH||n!=(PAYLOAD-off>BATCH?BATCH:PAYLOAD-off)){
    served_bad++;return;
 }
 served_chunks[p->unit.id-1][off/BATCH]++;
}
bool kernel_code_config(will_runtime_config_t *c,unsigned id){
 if(!c||(id!=1&&id!=2)||will_pages.count!=2||
    will_wcode_manifest_validate(&will_pages)!=WILL_OK||
    will_wcode_catalog_validate(&will_pages_catalog)!=WILL_OK)return false;
 for(unsigned i=0;i<2;i++){
  const will_code_page_t*p=&will_pages.pages[i];
  const will_code_unit_t*u=will_wcode_unit(&will_pages_catalog,p->unit.id);
  if(!u||p->unit.provider!=1||u->provider!=1||p->unit.byte_size!=PAYLOAD||u->byte_size!=PAYLOAD||
     p->unit.version!=u->version||memcmp(p->unit.build_id,u->build_id,sizeof u->build_id))return false;
  if(id==1&&(!will_wcode_page_matches_digest(p,provider_images[i].bytes,PAYLOAD)||
           !will_wcode_matches_digest(u,provider_images[i].bytes,PAYLOAD)))return false;
 }
 c->pages=&will_pages;c->catalog=&will_pages_catalog;
 c->images=id==1?provider_images:NULL;c->image_count=id==1?2:0;
 c->code_observed=observed;c->code_observer_ctx=NULL;
 return true;
}
static void owner_sample(will_runtime_t *rt,void *ctx){
 (void)ctx;sampled=(sample_t){0};
 if(rt){
  will_wcp_stats(will_runtime_transport(rt),&sampled.wcp);
  will_runtime_owner_stats(rt,&sampled.owner);
  sampled.served_requests=served_requests;sampled.served_bytes=served_bytes;sampled.served_bad=served_bad;memcpy(sampled.chunks,served_chunks,sizeof served_chunks);
  sampled.ok=will_wcp_espnow_diag_sample(&sampled.radio);
 }
 xSemaphoreGive(event);
}
static bool take(will_runtime_t *rt,sample_t *s){
 if(!event)event=xSemaphoreCreateBinaryStatic(&event_storage);
 if(!event||will_runtime_post(rt,owner_sample,NULL)!=WILL_OK||
    xSemaphoreTake(event,pdMS_TO_TICKS(5000))!=pdTRUE||!sampled.ok)return false;
 *s=sampled;return true;
}
bool kernel_code_provider_stats(will_runtime_t *rt){
 sample_t s;if(!take(rt,&s))return false;
 printf("KCODE PROVIDER served_requests=%llu served_bytes=%llu bad=%llu tx_frames=%llu rx_frames=%llu retries=%llu mac_failed=%llu owner_calls=%llu owner_max_gap_ms=%llu p1c0=%llu p1c1=%llu p1c2=%llu p1c3=%llu p2c0=%llu p2c1=%llu p2c2=%llu p2c3=%llu\n",
  (unsigned long long)s.served_requests,(unsigned long long)s.served_bytes,(unsigned long long)s.served_bad,
  (unsigned long long)s.wcp.tx_frames,(unsigned long long)s.wcp.rx_frames,(unsigned long long)s.wcp.retries,
  (unsigned long long)s.wcp.mac_failed,(unsigned long long)s.owner.calls,(unsigned long long)s.owner.max_gap_ms,
  (unsigned long long)s.chunks[0][0],(unsigned long long)s.chunks[0][1],
  (unsigned long long)s.chunks[0][2],(unsigned long long)s.chunks[0][3],
  (unsigned long long)s.chunks[1][0],(unsigned long long)s.chunks[1][1],
  (unsigned long long)s.chunks[1][2],(unsigned long long)s.chunks[1][3]);
 return true;
}
static will_status_t fetch(void *ctx,const will_code_page_t *p,unsigned off,void *dst,unsigned n){
 if(!p||p->unit.provider!=1||p->unit.id<1||p->unit.id>2||off>PAYLOAD||n>PAYLOAD-off)return WILL_ERR_INVALID;
 ++pull_calls;will_status_t rc=will_runtime_page_pull(ctx,p,off,dst,n);
 if(rc==WILL_OK)pull_bytes+=n;else ++pull_errors;
 return rc;
}
static unsigned batch(void *ctx,const will_code_page_t *p){(void)ctx;(void)p;return BATCH;}
static bool filled(const esp_partition_t*p,unsigned a,unsigned n,unsigned value){
 uint8_t b[512];for(unsigned k=0;k<n;k+=sizeof b){
  if(esp_partition_read(p,a+k,b,sizeof b)!=ESP_OK)return false;
  for(unsigned j=0;j<sizeof b;j++)if(b[j]!=value)return false;
 }return true;
}
static unsigned offset_of(unsigned mode,unsigned sample){static const unsigned off[2][2]={{0x50000,0x74000},{0x6c000,0x90000}};return off[mode][sample];}
static bool preflight(unsigned mode,unsigned sample){
 const esp_partition_t*p=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"will_code16");
 const esp_partition_t*g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
 if(!p||p->address!=0x400000||p->size!=0x100000||p->encrypted||p->readonly||
    !g||g->address!=0x2ec000||g->size!=PAGE||g->encrypted)return false;
 return filled(g,0,PAGE,0)&&filled(p,offset_of(mode,sample),mode?2*PAGE:65536+3*PAGE,255);
}
static bool open_code(will_runtime_t *rt,unsigned mode,unsigned sample){
 will_wcode_loader_config_t c={.ctx=rt,.pull=fetch,.batch=batch};
 if(!mode)c.io.write_quantum=8192;
 return (mode?will_wcode_start_footer_partition(&will_pages,&c,"will_code16",offset_of(mode,sample),2,false):
              will_wcode_start_index_partition(&will_pages,&c,"will_code16",offset_of(mode,sample),3))==WILL_OK;
}
static bool pure(unsigned iterations,uint32_t *value){
 for(unsigned i=0;i<iterations;i++){
  *value=0;if(will_wcode_run(100,1,21,0,0,value)!=WILL_OK||*value!=43)return false;
 }return true;
}
typedef struct {will_status_t inner;uint32_t value;uintptr_t expected;} nested_t;
static void data_body(void *pointer,uint32_t bytes,void *arg){
 nested_t *n=arg;
 if(bytes!=4096||(uintptr_t)pointer!=n->expected)return;
 n->inner=will_wcode_run(150,1,(uintptr_t)pointer,1024,0,&n->value);
 /* If data-fault recovery fails, existing abandon_nested() unwinds
  * to the outer scope before this assignment. Outer status is checked. */
}
static bool nested(will_runtime_t *rt,will_mem_ref_t ref,uint32_t *value){
 unsigned l0,s0,r0,l1,s1,r1;uintptr_t ignored,pc;
 will_pair_fault_sample(&l0,&s0,&r0,&ignored);
 nested_t n={.inner=WILL_ERR_INVALID,.value=0,.expected=(uintptr_t)ref.address};
 will_status_t outer=will_vmem_run(will_runtime_memory(rt),ref,12000,data_body,&n);
 will_pair_fault_sample(&l1,&s1,&r1,&pc);
 *value=n.value;
 printf("KCODE NEST_PROOF outer=%d inner=%d data_loads=%u data_stores=%u data_restores=%u pc=%08lx sum=%lu\n",
        (int)outer,(int)n.inner,l1-l0,s1-s0,r1-r0,(unsigned long)pc,(unsigned long)n.value);
 return outer==WILL_OK&&n.inner==WILL_OK&&n.value==1047552&&l1-l0==1&&s1-s0==0&&r1-r0==1;
}
/* A separate, untimed check; the code window is already open but no
 * remotely mapped instruction runs. A reverse data entry must fail without
 * executing its body and without unwinding/pin invalidating the code scope. */
typedef struct {will_wdsm_memory_t *mem;will_mem_ref_t ref;bool body_ran;} reverse_t;
static void forbidden_data_body(void *p,uint32_t n,void *ctx) {
    (void)p;(void)n;((reverse_t*)ctx)->body_ran=true;
}
static will_status_t reverse_code_body(uintptr_t pc,void *ctx) {
    (void)pc;reverse_t *r=ctx;
    if(!will_wcode_execution_active_here())return WILL_ERR_IO;
    will_status_t rc=will_vmem_run(r->mem,r->ref,1000,forbidden_data_body,r);
    return rc==WILL_ERR_BUSY&&!r->body_ran&&will_wcode_execution_active_here()?
        WILL_OK:WILL_ERR_IO;
}
static bool reverse_order_is_blocked(will_runtime_t *rt,will_mem_ref_t ref) {
    reverse_t r={.mem=will_runtime_memory(rt),.ref=ref};
    will_status_t rc=will_wcode_controlled_call(&will_pages,150,1,reverse_code_body,&r);
    bool ok=rc==WILL_OK&&!r.body_ran&&will_wcode_scope_idle();
    printf("KCODE REVERSE_SCOPE blocked=%u status=%d\n",ok,(int)rc);
    return ok;
}
static bool report(const char *phase,unsigned mode,unsigned trial,uint64_t us,uint32_t value,
    const sample_t *before,const sample_t *after,will_code_stats_t *out,will_code_footer_storage_stats_t *storage){
 will_code_stats_t s=will_wcode_fault_stats();will_code_footer_storage_stats_t st={0};
 if(!will_wcode_footer_storage_stats(&st))return false;
 printf("KCODE %s mode=%u sample=%u status=0 value=%lu us=%llu faults=%llu downloads=%llu flash_hits=%llu pull_bytes=%llu pull_calls=%u pull_errors=%u recovered=%llu quarantined=%u scan_us=%llu read_us=%llu erase_us=%llu write_us=%llu verify_us=%llu commit_us=%llu map_us=%llu program_calls=%u program_bytes=%u erase_calls=%u erase_sectors=%u phys_read_us=%llu phys_program_us=%llu phys_erase_us=%llu max_flash_api_us=%llu\n",
  phase,mode,trial,(unsigned long)value,(unsigned long long)us,(unsigned long long)s.faults,
  (unsigned long long)s.downloads,(unsigned long long)s.flash_hits,(unsigned long long)s.bytes,pull_calls,pull_errors,
  (unsigned long long)s.recovered,s.footer_quarantined,(unsigned long long)s.footer_scan_us,
  (unsigned long long)s.footer_read_us,(unsigned long long)s.erase_us,(unsigned long long)s.write_us,
  (unsigned long long)s.verify_us,(unsigned long long)s.commit_us,(unsigned long long)s.map_us,
  st.program_calls,st.program_bytes,st.erase_calls,st.erase_sectors,
  (unsigned long long)st.read_us,(unsigned long long)st.program_us,(unsigned long long)st.erase_us,(unsigned long long)st.max_io_us);
 printf("KCODE NET mode=%u sample=%u phase=%s tx_frames=%llu rx_frames=%llu tx_bytes=%llu rx_bytes=%llu retries=%llu fragment_retries=%llu mac_failed=%llu rx_dropped=%llu auth_failed=%llu window_busy=%lu owner_calls=%llu owner_max_gap_before_ms=%llu owner_max_gap_after_ms=%llu\n",
  mode,trial,phase,(unsigned long long)(after->wcp.tx_frames-before->wcp.tx_frames),
  (unsigned long long)(after->wcp.rx_frames-before->wcp.rx_frames),(unsigned long long)(after->wcp.tx_bytes-before->wcp.tx_bytes),
  (unsigned long long)(after->wcp.rx_bytes-before->wcp.rx_bytes),(unsigned long long)(after->wcp.retries-before->wcp.retries),
  (unsigned long long)(after->wcp.fragment_retries-before->wcp.fragment_retries),(unsigned long long)(after->wcp.mac_failed-before->wcp.mac_failed),
  (unsigned long long)(after->wcp.rx_dropped-before->wcp.rx_dropped),(unsigned long long)(after->wcp.auth_failed-before->wcp.auth_failed),
  (unsigned long)(after->radio.window_busy-before->radio.window_busy),(unsigned long long)(after->owner.calls-before->owner.calls),
  (unsigned long long)before->owner.max_gap_ms,(unsigned long long)after->owner.max_gap_ms);
 if(after->wcp.auth_failed!=before->wcp.auth_failed)return false;
 *out=s;*storage=st;return true;
}
static void heaprow(const char *where,unsigned mode,unsigned trial){
 printf("KCODE HEAP mode=%u sample=%u phase=%s internal_free=%u internal_largest=%u psram_free=%u psram_largest=%u stack_highwater=%u\n",
  mode,trial,where,(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT),
  (unsigned)uxTaskGetStackHighWaterMark(NULL));
}
static bool execute(will_runtime_t *rt,unsigned mode,unsigned trial,const will_mem_ref_t *ref){
 if(!rt||mode>1||trial>1||((trial==1)!= (ref!=NULL))||will_runtime_state(rt)!=WILL_RUNTIME_ACTIVE||
   (consumed&(1u<<(2*mode+trial)))||!preflight(mode,trial))return false;
 consumed|=1u<<(2*mode+trial);
 pull_calls=pull_bytes=pull_errors=0;sample_t before,after;heaprow("PREOPEN",mode,trial);
 will_code_stats_t s;will_code_footer_storage_stats_t st;
 if(!take(rt,&before))return false;
 uint64_t t=esp_timer_get_time();
 if(!open_code(rt,mode,trial)){heaprow("OPEN_FAIL",mode,trial);return false;}
 uint64_t dt=esp_timer_get_time()-t;heaprow("POSTOPEN",mode,trial);
 if(!take(rt,&after)||!report("START",mode,trial,dt,0,&before,&after,&s,&st)||
    s.recovered||s.downloads||st.program_calls||st.erase_calls)return false;
 uint32_t v=0;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();
 bool good=ref?nested(rt,*ref,&v):pure(1,&v);dt=esp_timer_get_time()-t;heaprow(good?"POSTCOLD":"COLD_FAIL",mode,trial);
 if(!good||!take(rt,&after)||!report(ref?"NEST_COLD":"COLD",mode,trial,dt,v,&before,&after,&s,&st))return false;
 if(ref&&!reverse_order_is_blocked(rt,*ref))return false;
 if(s.faults!=2||s.downloads!=2||s.bytes!=CODE_BYTES||pull_calls!=8||pull_bytes!=CODE_BYTES||pull_errors||
    st.program_calls!=8||st.program_bytes!=(mode?32768u:42872u)||
    st.erase_sectors!=(mode?0u:12u)||st.erase_calls!=(mode?0u:4u))return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();
 good=pure(1000,&v);dt=esp_timer_get_time()-t;
 if(!good||!take(rt,&after)||!report("HOT1000",mode,trial,dt,v,&before,&after,&s,&st)||
    s.faults!=2||s.downloads!=2||pull_calls!=8||st.program_calls!=8)return false;
 if(will_wcode_stop(rt)!=WILL_OK)return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();
 if(!open_code(rt,mode,trial))return false;
 dt=esp_timer_get_time()-t;
 if(!take(rt,&after)||!report("SCAN",mode,trial,dt,0,&before,&after,&s,&st)||
    s.recovered!=2||s.footer_quarantined||s.downloads||st.program_calls||st.erase_calls)return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();
 good=pure(1,&v);dt=esp_timer_get_time()-t;
 if(!good||!take(rt,&after)||!report("REOPEN",mode,trial,dt,v,&before,&after,&s,&st)||
    s.faults!=2||s.flash_hits!=2||s.downloads||s.bytes||pull_calls!=8||st.program_calls||st.erase_calls)return false;
 if(will_wcode_stop(rt)!=WILL_OK)return false;
 printf("KCODE PASS mode=%u sample=%u value=43\n",mode,trial);return true;
}
bool will_kernel_code_bench(will_runtime_t *rt,unsigned mode,unsigned trial){
 bool ok=execute(rt,mode,trial,NULL);if(!ok)puts("KCODE FAIL pure");return ok;
}
bool will_kernel_code_nested(will_runtime_t *rt,unsigned mode,unsigned trial,will_mem_ref_t ref){
 bool ok=execute(rt,mode,trial,&ref);if(!ok)puts("KCODE FAIL nested");return ok;
}
bool kernel_code_command(will_runtime_t *rt,unsigned id,const char *cmd){
 if(!strcmp(cmd,"CODESTAT"))return kernel_code_provider_stats(rt);
 unsigned mode,trial;char extra;
 if(id==2&&sscanf(cmd,"CODE %u %u %c",&mode,&trial,&extra)==2)return will_kernel_code_bench(rt,mode,trial);
 return false;
}
