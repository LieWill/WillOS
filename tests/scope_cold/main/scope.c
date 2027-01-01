/* Test-only, manually armed two C61s. Provider has no writable cache path.
 * Scope PCs are borrowed within callbacks only and never sent or retained. */
#include "pair.h"
#include "sdkconfig.h"
#include "willos/runtime/transport.h"
#include "willos/net/wcp_espnow.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/elf.h"
#include "esp_partition.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_psram.h"
#include "hal/mmu_ll.h"
#include "soc/ext_mem_defs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NODE=FIXTURE_NODE, PAYLOAD=16252, PAGE=16384, BATCH=4096, WORDS=1024, HOT=30000 };
_Static_assert(CONFIG_MMU_PAGE_SIZE==16384 && WILL_CODE_SIZE==16384,"actual code geometry");
#if defined(CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE) || defined(CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION) || defined(CONFIG_ESP_WIFI_NVS_ENABLED)
#error "Scope experiment must not persist Wi-Fi or PHY calibration"
#endif
extern const will_code_manifest_t will_pages;
extern const will_code_catalog_t will_pages_catalog;
extern const will_code_footer_manifest_t will_footer_manifest;
extern const uint8_t page1[] asm("_binary_page_1_bin_start");
extern const uint8_t page2[] asm("_binary_page_2_bin_start");
static const will_runtime_code_t images[2]={{1,page1,PAYLOAD},{2,page2,PAYLOAD}};
#if FIXTURE_NODE==1
static const uint8_t self_mac[6]=MAC_1, peer_mac[6]=MAC_2;
#else
static const uint8_t self_mac[6]=MAC_2, peer_mac[6]=MAC_1;
#endif
static uint64_t epoch;
static will_runtime_t *rt;
static atomic_bool online;
static uint64_t served[2][4], served_bytes, served_bad;
static unsigned whole_calls, pull_calls, pull_bytes, pull_errors;
static const esp_partition_t *scratch;
static unsigned stage;
static bool sealed;
static unsigned unexpected;
static StaticSemaphore_t sample_storage, compete_storage, compete_done_storage;
static SemaphoreHandle_t sample_event, compete_start, compete_done;
static uint32_t data[WORDS];
typedef struct {will_wcp_stats_t net;will_wcp_espnow_diag_t radio;
    uint64_t chunks[2][4], bytes,bad;bool ok;} sample_t;
static sample_t sampled;

static void halt(void){for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void fail(const char *why){printf("SCOPECOLD FAIL stage=%u reason=%s\n",stage,why);sealed=true;}
static bool filled(const esp_partition_t *p,unsigned n,uint8_t byte){
 uint8_t b[512];
 for(unsigned a=0;a<n;a+=sizeof b){
   if(esp_partition_read(p,a,b,sizeof b)!=ESP_OK)return false;
   for(unsigned i=0;i<sizeof b;i++)if(b[i]!=byte)return false;
 }
 return true;
}
static bool guard_ok(void){
 const esp_partition_t *g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
 return g&&g->address==0x2ec000&&g->size==PAGE&&!g->encrypted&&filled(g,PAGE,0);
}
static bool blank_preflight(void){
 if(NODE!=2||!guard_ok())return false;
 if(!scratch){
   if(esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"will_scope_cold"))return false;
   if(esp_partition_register_external(NULL,0x600000u,0x100000u,"will_scope_cold",
       ESP_PARTITION_TYPE_DATA,0x40,&scratch)!=ESP_OK)return false;
 }
 return scratch&&scratch->address==0x600000u&&scratch->size==0x100000u&&
   !scratch->encrypted&&!scratch->readonly&&scratch->erase_size==4096&&filled(scratch,0x100000u,255);
}
static void observed(void *ctx,uint8_t peer,const will_code_page_t *p,unsigned off,unsigned n){
 (void)ctx;
 if(NODE!=1||peer!=2||!p||p->unit.provider!=1||p->unit.id<1||p->unit.id>2||
    off>=PAYLOAD||off%BATCH||n!=(PAYLOAD-off>BATCH?BATCH:PAYLOAD-off)){served_bad++;return;}
 served[p->unit.id-1][off/BATCH]++;served_bytes+=n;
}
static bool config_pages(will_runtime_config_t *c){
 if(will_pages.count!=2||will_pages.functions!=4||
    will_wcode_manifest_validate(&will_pages)!=WILL_OK||
    will_wcode_catalog_validate(&will_pages_catalog)!=WILL_OK||
    !will_wcode_footer_manifest_valid(&will_footer_manifest))return false;
 for(unsigned i=0;i<2;i++){
   const will_code_page_t *p=&will_pages.pages[i];
   const will_code_unit_t *u=will_wcode_unit(&will_pages_catalog,p->unit.id);
   if(p->unit.id!=i+1||p->unit.provider!=1||p->unit.byte_size!=PAYLOAD||!u||
      u->provider!=1||u->byte_size!=PAYLOAD)return false;
   if(NODE==1&&(!will_wcode_page_matches_digest(p,images[i].bytes,PAYLOAD)||
                 !will_wcode_matches_digest(u,images[i].bytes,PAYLOAD)))return false;
 }
 c->pages=&will_pages;c->catalog=&will_pages_catalog;
 c->footer_manifest=&will_footer_manifest;
 c->images=NODE==1?images:NULL;c->image_count=NODE==1?2:0;
 c->code_observed=observed;return true;
}
static void tick(will_wcp_t *net,uint64_t now,void *ctx){
 (void)net;(void)ctx;will_runtime_update(rt,now);
 bool on=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE&&will_mem_peer_online(will_runtime_memory(rt));
 if(on&&!atomic_exchange(&online,true)){
   will_wcp_peer_limits_t l={0};
   if(!will_wcp_peer_limits(will_runtime_transport(rt),3-NODE,&l)||!l.secure||
      !l.compact||l.frame_limit!=1470){fail("negotiated_link");return;}
   printf("SCOPECOLD ONLINE node=%u secure=1 phy=HT20_72.2 frame=%u\n",NODE,(unsigned)l.frame_limit);
 }
 if(!on&&atomic_exchange(&online,false))puts("SCOPECOLD OFFLINE");
}
static void owner(void *arg){
 (void)arg;static will_wcp_espnow_config_t radio={.channel=6,.secure=true,.peer_count=1,.phy_policy=WILL_ESPNOW_PHY_PROFILE,.pmk=PMK};
 will_net_profile_t inherit={0};
 if(!will_net_profile_resolve(&inherit,&radio.profile)||
    radio.profile.control.phy!=WILL_NET_HT20_72M2||radio.profile.data.phy!=WILL_NET_HT20_72M2||
    radio.profile.control.window!=2||radio.profile.data.window!=4){fail("profile");halt();}
 will_wcp_config_t net={.local_id=NODE,.secure=true,.epoch=epoch,.frame_limit=1470,.peer_count=1,
    .peers={{.id=3-NODE,.encrypted=true,.lmk=LMK}}};
 memcpy(net.peers[0].mac,peer_mac,6);
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 radio.peers[0]=net.peers[0];net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t c={.network=net,.master=1,.roster=3,.base=0x10000000u,.page_size=4096,
    .job_priority=3,.peer_pages=true};
 if(!net.credit_wait||!config_pages(&c)){fail("runtime_config");halt();}
 rt=will_runtime_open(&c);if(!rt){fail("runtime_open");halt();}
 while(will_wcp_espnow_until(will_runtime_transport(rt),tick,NULL,will_runtime_prepare_wait(rt))){}
 fail("transport_stopped");halt();
}
static void owner_sample(will_runtime_t *r,void *ctx){
 (void)ctx;sampled=(sample_t){0};will_wcp_stats(will_runtime_transport(r),&sampled.net);
 sampled.ok=will_wcp_espnow_diag_sample(&sampled.radio);
 memcpy(sampled.chunks,served,sizeof served);sampled.bytes=served_bytes;sampled.bad=served_bad;
 xSemaphoreGive(sample_event);
}
static bool take(sample_t *s){
 if(!rt||will_runtime_post(rt,owner_sample,NULL)!=WILL_OK||
    xSemaphoreTake(sample_event,pdMS_TO_TICKS(5000))!=pdTRUE||!sampled.ok)return false;
 *s=sampled;return true;
}
static bool good_phy(const sample_t *s){
 return s->radio.rx_ht20_sgi7>0 && !s->radio.rx_ht40_sgi7 &&
    s->radio.cb_mcs7_sgi>0 && s->radio.cb_mcs7_sgi==s->radio.cb_rate_other &&
    !s->radio.cb_rate6&&!s->radio.cb_rate24&&!s->radio.cb_rate_unknown;
}
static void stats(void){
 sample_t s;if(!take(&s)){fail("stats");return;}
 printf("SCOPECOLD STAT node=%u tx=%llu rx=%llu retries=%llu auth=%llu dropped=%llu macfail=%llu phy_ok=%u pending=%u bytes=%llu bad=%llu p1c0=%llu p1c1=%llu p1c2=%llu p1c3=%llu p2c0=%llu p2c1=%llu p2c2=%llu p2c3=%llu\n",
    NODE,s.net.tx_frames,s.net.rx_frames,s.net.retries,s.net.auth_failed,s.net.rx_dropped,s.net.mac_failed,(unsigned)good_phy(&s),(unsigned)s.radio.pending,
    s.bytes,s.bad,s.chunks[0][0],s.chunks[0][1],s.chunks[0][2],s.chunks[0][3],s.chunks[1][0],s.chunks[1][1],s.chunks[1][2],s.chunks[1][3]);
}
static will_status_t fetch(void *ctx,const will_code_page_t *p,unsigned off,void *dst,unsigned n){
 if(NODE!=2||!p||p->unit.id<1||p->unit.id>2||off>PAYLOAD||n>PAYLOAD-off)return WILL_ERR_INVALID;
 pull_calls++;will_status_t s=will_runtime_page_pull(ctx,p,off,dst,n);
 if(s==WILL_OK)pull_bytes+=n;else pull_errors++;return s;
}
static will_status_t fetch_whole(void *ctx,const will_code_page_t *p,void *dst,unsigned n){
 if(NODE!=2||!p||p->unit.id<1||p->unit.id>2||n!=PAYLOAD)return WILL_ERR_INVALID;
 whole_calls++;will_status_t s=will_runtime_page_pull_whole_batched(ctx,p,dst,n,BATCH);
 if(s==WILL_OK)pull_bytes+=n;else pull_errors++;return s;
}
static unsigned batch(void *ctx,const will_code_page_t *p){(void)ctx;(void)p;return BATCH;}
static bool storage(unsigned n){
 will_code_footer_storage_stats_t s={0};
 if(!will_wcode_footer_storage_stats(&s))return false;
 printf("SCOPECOLD STORAGE stage=%u program_calls=%u program=%u erase_calls=%u erase_sectors=%u\n",
    stage,s.program_calls,s.program_bytes,s.erase_calls,s.erase_sectors);
 return s.program_bytes==n&&!s.erase_calls&&!s.erase_sectors;
}
static will_status_t reject_body(uintptr_t pc,void *ctx){(void)pc;(void)ctx;unexpected++;return WILL_ERR_IO;}
static bool application_scope(void *ctx){return will_runtime_application_task((const will_runtime_t*)ctx);}
static will_status_t owner_reject_result;
static void owner_reject(will_runtime_t *r,void *ctx){
 (void)r;(void)ctx;owner_reject_result=will_wcode_execute_scope(&will_pages,150,1,1,reject_body,NULL);
 xSemaphoreGive(sample_event);
}
typedef uint32_t (*fn_t)(uintptr_t,uintptr_t,uintptr_t);
typedef struct {unsigned which;uint32_t value,errors;uint64_t usec,sum;
   unsigned guard_before,guard_after;will_code_stats_t before,after;} job_t;
static will_status_t branch_body(uintptr_t pc,void *ctx){
 job_t *j=ctx;uintptr_t expected=0;
 if(will_wcode_resolve(&will_pages,150,1,&expected)!=WILL_OK||pc!=expected||
    !will_wcode_scope_snapshot(&j->before,&j->guard_before))return WILL_ERR_IO;
 fn_t f=(fn_t)pc;uint64_t t=esp_timer_get_time();
 j->value=f((uintptr_t)data,j->which==1?1023:1024,0);j->usec=esp_timer_get_time()-t;
 if(!will_wcode_scope_snapshot(&j->after,&j->guard_after))return WILL_ERR_IO;
 for(unsigned i=0;i<WORDS;i++){uint32_t e=(i+1u)*(j->which==1?1u:2u);if(data[i]!=e)j->errors++;j->sum+=data[i];}
 return j->errors?WILL_ERR_IO:WILL_OK;
}
static bool report_job(const char *name,const job_t *j,const sample_t *a,const sample_t *b){
 printf("SCOPECOLD STEP case=%s value=%lu errors=%lu sum=%llu us=%llu guard_faults=%u faults=%llu downloads=%llu bytes=%llu tx=%llu rx=%llu retries=%llu auth=%llu dropped=%llu whole=%u pulls=%u pull_bytes=%u pull_errors=%u\n",
 name,(unsigned long)j->value,(unsigned long)j->errors,j->sum,j->usec,j->guard_after-j->guard_before,
 j->after.faults-j->before.faults,j->after.downloads-j->before.downloads,j->after.bytes-j->before.bytes,
 b->net.tx_frames-a->net.tx_frames,b->net.rx_frames-a->net.rx_frames,b->net.retries-a->net.retries,
 b->net.auth_failed-a->net.auth_failed,b->net.rx_dropped-a->net.rx_dropped,whole_calls,pull_calls,pull_bytes,pull_errors);
 return a->net.auth_failed==b->net.auth_failed&&!pull_errors&&good_phy(b);
}
static bool cold(unsigned n){
 if(NODE!=2||sealed||n!=stage+1u||n>2)return false;
 if(n==1){
   if(!blank_preflight())return false;
   will_wcode_loader_config_t c={.ctx=rt,.pull=fetch,.whole_pull=fetch_whole,.batch=batch,
       .footer_manifest=&will_footer_manifest,.scope_allowed=application_scope};
   if(will_wcode_start_footer_lru_partition(&will_footer_manifest,&c,"will_scope_cold")!=WILL_OK)return false;
   will_code_stats_t p=will_wcode_fault_stats();
   if(p.footer_slots!=64||p.footer_free_slots!=64||p.downloads||!storage(0))return false;
   will_status_t abi=will_wcode_execute_scope(&will_pages,150,1,2,reject_body,NULL);
   will_status_t version=will_wcode_execute_scope(&will_pages,150,2,1,reject_body,NULL);
   printf("SCOPECOLD NEG abi=%d version=%d body=%u\n",abi,version,unexpected);
   if(abi!=WILL_ERR_STALE||version!=WILL_ERR_STALE||unexpected)return false;
   if(will_runtime_post(rt,owner_reject,NULL)!=WILL_OK||
      xSemaphoreTake(sample_event,pdMS_TO_TICKS(5000))!=pdTRUE)return false;
   printf("SCOPECOLD OWNER_REJECT rc=%d body=%u\n",owner_reject_result,unexpected);
   if(owner_reject_result!=WILL_ERR_INVALID||unexpected||!storage(0))return false;
   for(unsigned i=0;i<WORDS;i++)data[i]=i+1u;
 }
 sample_t before,after;job_t j={.which=n};if(!take(&before))return false;
 will_status_t rc=will_wcode_execute_scope(&will_pages,150,1,1,branch_body,&j);
 if(!take(&after)||!report_job(n==1?"COLD1":"COLD2",&j,&before,&after))return false;
 const uint64_t sum=n==1?524800u:1049600u;
 if(rc!=WILL_OK||j.value!=(n==1?UINT32_MAX:1049600u)||j.errors||j.sum!=sum||
    j.guard_before||j.guard_after!=1||j.after.faults-j.before.faults!=1||
    j.after.downloads-j.before.downloads!=1||j.after.bytes-j.before.bytes!=PAYLOAD||
    whole_calls!=n||pull_calls||pull_bytes!=n*PAYLOAD||!storage(n*PAGE))return false;
 stage=n;
 printf("SCOPECOLD PASS %s value=%lu\n",n==1?"COLD1":"COLD2",(unsigned long)j.value);return true;
}
static will_status_t hot_body(uintptr_t pc,void *ctx){
 job_t *j=ctx;uintptr_t expected=0;
 if(will_wcode_resolve(&will_pages,100,1,&expected)!=WILL_OK||pc!=expected||
    !will_wcode_scope_snapshot(&j->before,&j->guard_before))return WILL_ERR_IO;
 fn_t f=(fn_t)pc;uint64_t t=esp_timer_get_time();
 for(unsigned i=0;i<HOT;i++){uint32_t v=f(i,0,0);if(v!=2u*i+1u)j->errors++;j->sum+=v;}
 j->usec=esp_timer_get_time()-t;j->value=(uint32_t)j->sum;
 if(!will_wcode_scope_snapshot(&j->after,&j->guard_after))return WILL_ERR_IO;
 return j->errors?WILL_ERR_IO:WILL_OK;
}
static will_status_t busy_scope,busy_stop,busy_evict;static bool foreign_snapshot;
static void competitor(void *arg){
 (void)arg;xSemaphoreTake(compete_start,portMAX_DELAY);
 busy_scope=will_wcode_execute_scope(&will_pages,100,1,1,reject_body,NULL);
 busy_stop=will_wcode_stop(rt);busy_evict=will_wcode_footer_evict_cached_page(1);
 will_code_stats_t s;unsigned f;foreign_snapshot=will_wcode_scope_snapshot(&s,&f);
 xSemaphoreGive(compete_done);vTaskDelete(NULL);
}
static will_status_t pinned_body(uintptr_t pc,void *ctx){
 (void)ctx;fn_t f=(fn_t)pc;if(f(21,0,0)!=43)return WILL_ERR_IO;
 xSemaphoreGive(compete_start);
 if(xSemaphoreTake(compete_done,pdMS_TO_TICKS(5000))!=pdTRUE)return WILL_ERR_TIMEOUT;
 if(busy_scope!=WILL_ERR_BUSY||busy_stop!=WILL_ERR_BUSY||busy_evict!=WILL_ERR_BUSY||
    foreign_snapshot||unexpected||f(22,0,0)!=45)return WILL_ERR_IO;
 return WILL_OK;
}
static unsigned cancel_calls;
static will_status_t cancel_body(uintptr_t pc,void *ctx){
 (void)ctx;fn_t f=(fn_t)pc;cancel_calls++;
 return f(21,0,0)==43?WILL_ERR_CANCELLED:WILL_ERR_IO;
}
static will_status_t one_body(uintptr_t pc,void *ctx){(void)ctx;return ((fn_t)pc)(21,0,0)==43?WILL_OK:WILL_ERR_IO;}
static bool hot(void){
 if(NODE!=2||stage!=2||sealed)return false;
 sample_t before,after;job_t j={0};if(!take(&before))return false;
 will_status_t rc=will_wcode_execute_scope(&will_pages,100,1,1,hot_body,&j);
 if(!take(&after)||!report_job("HOT30000",&j,&before,&after)||rc||j.errors||
    j.sum!=UINT64_C(900000000)||j.guard_before||j.guard_after||
    j.after.faults!=j.before.faults||j.after.downloads!=j.before.downloads||
    j.after.bytes!=j.before.bytes||whole_calls!=2||pull_calls||pull_bytes!=2*PAYLOAD||!storage(2*PAGE))return false;
 compete_start=xSemaphoreCreateBinaryStatic(&compete_storage);compete_done=xSemaphoreCreateBinaryStatic(&compete_done_storage);
 if(!compete_start||!compete_done||xTaskCreate(competitor,"scope_compete",4096,NULL,3,NULL)!=pdPASS)return false;
 rc=will_wcode_execute_scope(&will_pages,100,1,1,pinned_body,NULL);
 printf("SCOPECOLD CONCURRENT rc=%d scope=%d stop=%d evict=%d foreign_snapshot=%u body=%u\n",
    rc,busy_scope,busy_stop,busy_evict,(unsigned)foreign_snapshot,unexpected);
 if(rc)return false;
 rc=will_wcode_execute_scope(&will_pages,100,1,1,cancel_body,NULL);
 will_status_t next=will_wcode_execute_scope(&will_pages,100,1,1,one_body,NULL);
 printf("SCOPECOLD CANCEL rc=%d calls=%u recover=%d\n",rc,cancel_calls,next);
 if(rc!=WILL_ERR_CANCELLED||cancel_calls!=1||next!=WILL_OK||!storage(2*PAGE)||
    whole_calls!=2||pull_calls||pull_errors||will_wcode_stop(rt)!=WILL_OK)return false;
 will_status_t offline=will_wcode_execute_scope(&will_pages,100,1,1,reject_body,NULL);
 printf("SCOPECOLD UNLOAD offline=%d body=%u\n",offline,unexpected);
 if(offline!=WILL_ERR_OFFLINE||unexpected)return false;
 stage=3;sealed=true;puts("SCOPECOLD PASS HOT30000");puts("SCOPECOLD COMPLETE manual=1 run_disabled=1");return true;
}
static bool line(char *out,size_t cap,bool initial){
 size_t n=0;uint64_t next=0;
 for(;;){uint64_t t=esp_timer_get_time();
   if(initial&&t>=next){printf("SCOPECOLD READY node=%u hw=16384 manual=1 blank_required=%u max_program=%u max_erase=0\n",NODE,NODE==2,NODE==2?32768u:0u);next=t+1000000;}
   int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(pdMS_TO_TICKS(10));continue;}
   if(c=='\r'||c=='\n'){if(n){out[n]=0;return true;}continue;}
   if(n+1>=cap)return false;
   out[n++]=(char)c;
 }
}
void app_main(void){
 setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 uint8_t mac[6];if(esp_read_mac(mac,ESP_MAC_WIFI_STA)!=ESP_OK||memcmp(mac,self_mac,6)||
    mmu_ll_get_page_size(0)!=MMU_PAGE_16KB||esp_psram_get_size()!=0x200000u){
   puts("SCOPECOLD REFUSED identity_or_geometry");halt();}
 if(NODE==2&&!blank_preflight()){
   for(;;){puts("SCOPECOLD CONSUMED_OR_UNAVAILABLE manual=1 run_disabled=1 cache_writes=0");vTaskDelay(pdMS_TO_TICKS(1000));}}
 char cmd[64];if(!line(cmd,sizeof cmd,true)||strlen(cmd)!=36||memcmp(cmd,"RUN ",4)){
   fail("arm_command");halt();}
 for(unsigned i=4;i<36;i++)if(!strchr("0123456789abcdef",cmd[i])){fail("nonce");halt();}
 char high[17];memcpy(high,cmd+4,16);high[16]=0;epoch=(strtoull(high,NULL,16)&UINT64_C(0x7ffffffffffffffc))+NODE;
 if(NODE==2&&!blank_preflight()){fail("arm_blank");halt();}
 sample_event=xSemaphoreCreateBinaryStatic(&sample_storage);
 if(!sample_event||xTaskCreate(owner,"scope_owner",12288,NULL,5,NULL)!=pdPASS){fail("owner_create");halt();}
 for(;;){
   if(!line(cmd,sizeof cmd,false)){fail("command_size");halt();}
   if(!atomic_load(&online)){puts("SCOPECOLD WAIT offline");continue;}
   if(!strcmp(cmd,"STAT")){stats();continue;}
   if(sealed){puts("SCOPECOLD SEALED no_write=1");continue;}
   if(NODE==2&&!strcmp(cmd,"COLD1")){if(!cold(1))fail("cold1");continue;}
   if(NODE==2&&!strcmp(cmd,"COLD2")){if(!cold(2))fail("cold2");continue;}
   if(NODE==2&&!strcmp(cmd,"HOT")){if(!hot())fail("hot");continue;}
   fail("command");
 }
}
