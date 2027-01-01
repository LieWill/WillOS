/* Single application worker. The sole runtime owner services actual encrypted
 * WCP pulls and WDSM; code and data fault trampolines never block in ISR.
 * Scratch ranges are independently blank-checked and sealed after one test. */
#include "p2_code_bench.h"
#include "sdkconfig.h"
#include "willos/runtime/transport.h"
#include "willos/net/wcp_espnow.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/elf.h"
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
static unsigned pull_calls,whole_calls,pull_bytes,pull_errors;
static unsigned consumed;
typedef struct {will_wcp_stats_t wcp;will_wcp_espnow_diag_t radio;will_runtime_owner_stats_t owner;
    uint64_t served_requests,served_bytes,served_bad,chunks[2][4];bool ok;} sample_t;
static StaticSemaphore_t event_storage;
static SemaphoreHandle_t event;
static sample_t sampled;
const will_runtime_code_t *p2_code_images(unsigned *count){if(count)*count=2;return provider_images;}
static void observed(void *ctx,uint8_t peer,const will_code_page_t *p,unsigned off,unsigned n){
 (void)ctx;served_requests++;served_bytes+=n;
 if(peer!=2||!p||p->unit.provider!=1||p->unit.id<1||p->unit.id>2||
    off>=PAYLOAD||off%BATCH||n!=(PAYLOAD-off>BATCH?BATCH:PAYLOAD-off)){
    served_bad++;return;
 }
 served_chunks[p->unit.id-1][off/BATCH]++;
}
bool p2_code_config(will_runtime_config_t *c,unsigned id){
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
 c->pages=&will_pages;c->catalog=&will_pages_catalog;c->footer_manifest=&will_footer_manifest;
 if(!will_wcode_footer_manifest_valid(&will_footer_manifest))return false;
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
bool p2_provider_stats(will_runtime_t *rt){
 sample_t s;if(!take(rt,&s))return false;
 printf("P2CODE PROVIDER served_requests=%llu served_bytes=%llu bad=%llu tx_frames=%llu rx_frames=%llu retries=%llu mac_failed=%llu owner_calls=%llu owner_max_gap_ms=%llu p1c0=%llu p1c1=%llu p1c2=%llu p1c3=%llu p2c0=%llu p2c1=%llu p2c2=%llu p2c3=%llu\n",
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
#if defined(CONFIG_WILL_WCODE_FOOTER_CACHE)&&!defined(CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN)
static will_status_t fetch_whole(void *ctx,const will_code_page_t *p,void *dst,unsigned n){
 if(!p||p->unit.provider!=1||p->unit.id<1||p->unit.id>2||n!=PAYLOAD)return WILL_ERR_INVALID;
 ++whole_calls;
 will_status_t rc=will_runtime_page_pull_whole_batched(ctx,p,dst,n,BATCH);
 if(rc==WILL_OK)pull_bytes+=n;else ++pull_errors;
 return rc;
}
#endif
static unsigned batch(void *ctx,const will_code_page_t *p){(void)ctx;(void)p;return BATCH;}
static bool filled(const esp_partition_t*p,unsigned a,unsigned n,unsigned value){
 uint8_t b[512];for(unsigned k=0;k<n;k+=sizeof b){
  if(esp_partition_read(p,a+k,b,sizeof b)!=ESP_OK)return false;
  for(unsigned j=0;j<sizeof b;j++)if(b[j]!=value)return false;
 }return true;
}
static const esp_partition_t *scratch[2];
static bool preflight(unsigned mode,bool chain){
#if !defined(CONFIG_WILL_WCODE_FOOTER_CACHE)||defined(CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN)
 /* Preserve eager baseline geometry and forbid production fallback if
  * the fixture was compiled without the actual selected backend. */
 if(chain)return false;
#endif
 const esp_partition_t*g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
 if(!g||g->address!=0x2ec000||g->size!=PAGE||g->encrypted||!filled(g,0,PAGE,0))return false;
 unsigned pa=mode?0x700000:0x600000;
 const char*label=chain?"will_code_footer":mode?"will_p2_footer":"will_p2_index";
 if(scratch[mode]||esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,label))return false;
 if(esp_partition_register_external(NULL,pa,0x100000,label,ESP_PARTITION_TYPE_DATA,0x40,&scratch[mode])!=ESP_OK)return false;
 const esp_partition_t*p=scratch[mode];
 if(!p||p->address!=pa||p->size!=0x100000||p->encrypted||p->readonly||p->erase_size!=4096)return false;
 return filled(p,0,0x100000,255);
}
static bool open_code(will_runtime_t *rt,unsigned mode,bool chain){
 will_wcode_loader_config_t c={.ctx=rt,.pull=fetch,.batch=batch,.footer_manifest=&will_footer_manifest};
 if(chain){
#if defined(CONFIG_WILL_WCODE_FOOTER_CACHE)&&!defined(CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN)
    c.whole_pull=fetch_whole;
    if(will_wcode_start_configured(&will_pages,&c)!=WILL_OK)return false;
    /* An unexpected compatibility fallback must never be exercised by a
     * cold execution; stop it before any code pull/program is possible. */
    will_code_footer_storage_stats_t st={0};
    if(will_wcode_fault_stats().footer_slots!=64||!will_wcode_footer_storage_stats(&st)){
        (void)will_wcode_stop(rt);return false;
    }
    return true;
#else
    return false;
#endif
 }
 if(!mode)c.io.write_quantum=8192;
 return (mode?will_wcode_start_footer_lru_partition(&will_footer_manifest,&c,"will_p2_footer"):
              will_wcode_start_index_partition(&will_pages,&c,"will_p2_index",0,WILL_CODE_SLOTS))==WILL_OK;
}
static bool pure(unsigned iterations,uint32_t *value){
 for(unsigned i=0;i<iterations;i++){
  *value=0;if(will_wcode_run(100,1,21,0,0,value)!=WILL_OK||*value!=43)return false;
 }return true;
}
static bool report(const char *phase,unsigned mode,unsigned trial,uint64_t us,uint32_t value,
    const sample_t *before,const sample_t *after,will_code_stats_t *out,will_code_footer_storage_stats_t *storage){
 will_code_stats_t s=will_wcode_fault_stats();will_code_footer_storage_stats_t st={0};
 if(!will_wcode_footer_storage_stats(&st))return false;
 printf("P2CODE %s mode=%u sample=%u status=0 value=%lu us=%llu faults=%llu downloads=%llu flash_hits=%llu pull_bytes=%llu pull_calls=%u whole_calls=%u pull_errors=%u recovered=%llu quarantined=%u scan_us=%llu read_us=%llu erase_us=%llu write_us=%llu verify_us=%llu commit_us=%llu map_us=%llu program_calls=%u program_bytes=%u erase_calls=%u erase_sectors=%u phys_read_us=%llu phys_program_us=%llu phys_erase_us=%llu max_flash_api_us=%llu slots=%u scanned=%u free=%u live=%u reclaims=%llu lru=%llu\n",
  phase,mode,trial,(unsigned long)value,(unsigned long long)us,(unsigned long long)s.faults,
  (unsigned long long)s.downloads,(unsigned long long)s.flash_hits,(unsigned long long)s.bytes,pull_calls,whole_calls,pull_errors,
  (unsigned long long)s.recovered,s.footer_quarantined,(unsigned long long)s.footer_scan_us,
  (unsigned long long)s.footer_read_us,(unsigned long long)s.erase_us,(unsigned long long)s.write_us,
  (unsigned long long)s.verify_us,(unsigned long long)s.commit_us,(unsigned long long)s.map_us,
  st.program_calls,st.program_bytes,st.erase_calls,st.erase_sectors,
  (unsigned long long)st.read_us,(unsigned long long)st.program_us,(unsigned long long)st.erase_us,(unsigned long long)st.max_io_us,s.footer_slots,s.footer_scanned_slots,s.footer_free_slots,s.footer_live_slots,(unsigned long long)s.footer_reclaims,(unsigned long long)s.footer_lru_evictions);
 printf("P2CODE NET mode=%u sample=%u phase=%s tx_frames=%llu rx_frames=%llu tx_bytes=%llu rx_bytes=%llu retries=%llu fragment_retries=%llu mac_failed=%llu rx_dropped=%llu auth_failed=%llu window_busy=%lu owner_calls=%llu owner_max_gap_before_ms=%llu owner_max_gap_after_ms=%llu\n",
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
 printf("P2CODE HEAP mode=%u sample=%u phase=%s internal_free=%u internal_largest=%u psram_free=%u psram_largest=%u stack_highwater=%u\n",
  mode,trial,where,(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT),
  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT),
  (unsigned)uxTaskGetStackHighWaterMark(NULL));
}
static bool execute(will_runtime_t *rt,unsigned mode,bool chain){
 unsigned trial=0;
 if(!rt||mode>1||(chain&&mode!=1)||will_runtime_state(rt)!=WILL_RUNTIME_ACTIVE||
   (consumed&(1u<<mode))||!preflight(mode,chain))return false;
 consumed|=1u<<mode;pull_calls=whole_calls=pull_bytes=pull_errors=0;
 sample_t before,after;will_code_stats_t s;will_code_footer_storage_stats_t st;
 heaprow("PREOPEN",mode,trial);
 if(!take(rt,&before))return false;
 uint64_t t=esp_timer_get_time();
 if(!open_code(rt,mode,chain)){heaprow("OPEN_FAIL",mode,trial);return false;}
 uint64_t dt=esp_timer_get_time()-t;heaprow("POSTOPEN",mode,trial);
 if(!take(rt,&after)||!report("START",mode,trial,dt,0,&before,&after,&s,&st)||
    s.recovered||s.downloads||st.program_calls||st.erase_calls||
    (mode&&(s.footer_scanned_slots!=64||s.footer_free_slots!=64)))return false;
 uint32_t v=0;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();bool good=pure(1,&v);dt=esp_timer_get_time()-t;
 heaprow(good?"POSTCOLD":"COLD_FAIL",mode,trial);
 if(!good||!take(rt,&after)||!report("COLD",mode,trial,dt,v,&before,&after,&s,&st)||
    s.faults!=2||s.downloads!=2||s.bytes!=CODE_BYTES||(chain?whole_calls!=2||pull_calls:pull_calls!=8||whole_calls)||pull_bytes!=CODE_BYTES||pull_errors||
    st.program_calls!=8||st.program_bytes!=(mode?32768u:42872u)||
    st.erase_sectors!=(mode?0u:12u)||st.erase_calls!=(mode?0u:4u))return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();good=pure(1000,&v);dt=esp_timer_get_time()-t;
 if(!good||!take(rt,&after)||!report("HOT1000",mode,trial,dt,v,&before,&after,&s,&st)||
    s.faults!=2||s.downloads!=2||(chain?whole_calls!=2||pull_calls:pull_calls!=8||whole_calls)||st.program_calls!=8)return false;
 if(will_wcode_stop(rt)!=WILL_OK)return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();
 if(!open_code(rt,mode,chain))return false;
 dt=esp_timer_get_time()-t;
 if(!take(rt,&after)||!report("SCAN",mode,trial,dt,0,&before,&after,&s,&st)||
    s.recovered!=2||s.footer_quarantined||s.downloads||st.program_calls||st.erase_calls||
    (mode&&(s.footer_scanned_slots!=64||s.footer_free_slots!=62||s.footer_live_slots!=2)))return false;
 if(!take(rt,&before))return false;
 t=esp_timer_get_time();good=pure(1,&v);dt=esp_timer_get_time()-t;
 if(!good||!take(rt,&after)||!report("REOPEN",mode,trial,dt,v,&before,&after,&s,&st)||
    s.faults!=2||s.flash_hits!=2||s.downloads||s.bytes||(chain?whole_calls!=2||pull_calls:pull_calls!=8||whole_calls)||st.program_calls||st.erase_calls)return false;
 if(mode&&!chain){
    if(!take(rt,&before))return false;
    t=esp_timer_get_time();
    if(will_wcode_footer_evict_cached_page(1)!=WILL_OK)return false;
    dt=esp_timer_get_time()-t;
    if(!take(rt,&after)||!report("RETIRE",mode,trial,dt,0,&before,&after,&s,&st)||
       st.program_calls!=1||st.program_bytes!=4||st.erase_calls!=1||st.erase_sectors!=4||
       s.footer_live_slots!=1||s.footer_free_slots!=63||s.footer_reclaims!=1)return false;
    if(!take(rt,&before))return false;
    t=esp_timer_get_time();good=pure(1,&v);dt=esp_timer_get_time()-t;
    if(!good||!take(rt,&after)||!report("REUSE",mode,trial,dt,v,&before,&after,&s,&st)||
       s.faults!=3||s.flash_hits!=2||s.downloads!=1||s.bytes!=PAYLOAD||pull_calls!=12||
       pull_bytes!=CODE_BYTES+PAYLOAD||pull_errors||st.program_calls!=5||
       st.program_bytes!=16388||st.erase_calls!=1||st.erase_sectors!=4)return false;
    if(will_wcode_stop(rt)!=WILL_OK)return false;
    if(!take(rt,&before))return false;
    t=esp_timer_get_time();
    if(!open_code(rt,mode,chain))return false;
    dt=esp_timer_get_time()-t;
    if(!take(rt,&after)||!report("RESCAN",mode,trial,dt,0,&before,&after,&s,&st)||
       s.recovered!=2||s.footer_scanned_slots!=64||s.footer_quarantined||st.program_calls||st.erase_calls)return false;
    if(!take(rt,&before))return false;
    t=esp_timer_get_time();good=pure(1,&v);dt=esp_timer_get_time()-t;
    if(!good||!take(rt,&after)||!report("REOPEN2",mode,trial,dt,v,&before,&after,&s,&st)||
       s.faults!=2||s.flash_hits!=2||s.downloads||pull_calls!=12||st.program_calls||st.erase_calls)return false;
 }
 if(will_wcode_stop(rt)!=WILL_OK)return false;
 if(chain){
    printf("P2COLD CHAIN whole_calls=%u legacy_calls=%u bytes=%u fixed_batch=%u expected_rpc=8\n",
        whole_calls,pull_calls,pull_bytes,BATCH);
    puts("P2COLD PASS value=43");
 }else printf("P2CODE PASS mode=%u value=43\n",mode);
 return true;
}
/* Existing P2 Footer cohort only: no pull, write or erase permitted.
 * Call once per mode; after any failure no write-resume is enabled. */
static bool reopen_only(will_runtime_t *rt,unsigned lazy){
 if(!rt||lazy>1||will_runtime_state(rt)!=WILL_RUNTIME_ACTIVE)return false;
 const esp_partition_t*g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
 if(!g||g->address!=0x2ec000||g->size!=PAGE||g->encrypted||!filled(g,0,PAGE,0))return false;
 if(!scratch[1]){
  if(esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"will_p2_footer")||
     esp_partition_register_external(NULL,0x700000,0x100000,"will_p2_footer",ESP_PARTITION_TYPE_DATA,0x40,&scratch[1])!=ESP_OK)return false;
 }
 const esp_partition_t*p=scratch[1];
 if(!p||p->address!=0x700000||p->size!=0x100000||p->encrypted||p->readonly||p->erase_size!=4096)return false;
 consumed|=2;
 will_wcode_loader_config_t c={.ctx=rt,.footer_manifest=&will_footer_manifest,
    .footer_read_only=true,.footer_lazy_blank_scan=lazy!=0};
 uint64_t t=esp_timer_get_time();
 if(will_wcode_start_footer_lru_partition(&will_footer_manifest,&c,"will_p2_footer")!=WILL_OK)return false;
 uint64_t scan=esp_timer_get_time()-t;
 will_code_footer_storage_stats_t st={0};
 will_code_stats_t s=will_wcode_fault_stats();
 bool ok=will_wcode_footer_storage_stats(&st)&&s.recovered==2&&s.footer_scanned_slots==64&&
    s.footer_pending_slots==(lazy?62u:0u)&&s.footer_free_slots==(lazy?0u:62u)&&
    !s.footer_quarantined&&!s.downloads&&!st.program_calls&&!st.erase_calls;
 printf("P2REOPEN SCAN lazy=%u us=%llu scan_us=%llu phys_read_us=%llu live=%u free=%u pending=%u recovered=%llu writes=%u erases=%u\n",
    lazy,(unsigned long long)scan,(unsigned long long)s.footer_scan_us,(unsigned long long)st.read_us,
    s.footer_live_slots,s.footer_free_slots,s.footer_pending_slots,(unsigned long long)s.recovered,st.program_calls,st.erase_calls);
 uint32_t v=0;t=esp_timer_get_time();
 if(ok)ok=pure(1,&v);
 uint64_t run=esp_timer_get_time()-t;s=will_wcode_fault_stats();
 if(ok)ok=will_wcode_footer_storage_stats(&st)&&s.faults==2&&s.flash_hits==2&&!s.downloads&&
    !s.bytes&&!st.program_calls&&!st.erase_calls&&v==43;
 bool stopped=will_wcode_stop(rt)==WILL_OK;
 printf("P2REOPEN %s lazy=%u value=%lu run_us=%llu total_us=%llu faults=%llu hits=%llu downloads=%llu writes=%u erases=%u\n",
    ok&&stopped?"PASS":"FAIL",lazy,(unsigned long)v,(unsigned long long)run,(unsigned long long)(scan+run),
    (unsigned long long)s.faults,(unsigned long long)s.flash_hits,(unsigned long long)s.downloads,st.program_calls,st.erase_calls);
 return ok&&stopped;
}
bool p2_code_command(will_runtime_t *rt,unsigned id,const char *cmd){
 if(!strcmp(cmd,"P2CODESTAT"))return p2_provider_stats(rt);
 unsigned mode;char extra;
 if(id==2&&sscanf(cmd,"P2REOPEN %u %c",&mode,&extra)==1){
    if(!reopen_only(rt,mode))puts("P2REOPEN FAIL");
    return true;
 }
 if(id==2&&!strcmp(cmd,"P2COLD")){
    if(!execute(rt,1,true))puts("P2COLD FAIL");
    return true;
 }
 if(id==2&&sscanf(cmd,"P2CODE %u %c",&mode,&extra)==1){
    if(!execute(rt,mode,false))puts("P2CODE FAIL");
    return true;
 }
 return false;
}
