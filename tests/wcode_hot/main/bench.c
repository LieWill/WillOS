/* Read-only exact previously validated Footer cache. Standalone offline;
 * does not open Wi-Fi, runtime, NVS or any storage writer. */
#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/footer.h"
#include "esp_partition.h"
#include "esp_mmu_map.h"
#include "esp_cpu.h"
#include "hal/mmu_ll.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#if defined(CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE) || defined(CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION)
#error Unexpected Flash write configuration
#endif
_Static_assert(CONFIG_MMU_PAGE_SIZE==16384 && WILL_CODE_SIZE==16384,"real 16K MMU");
extern const will_code_manifest_t will_pages;
extern const will_code_footer_manifest_t will_footer_manifest;
extern void will_code_hot_compare_set(bool legacy);
enum { PA=0x700000, REGION=1048576, PAGE=16384, ROUNDS=30, N_CALL=1000 };
static const esp_partition_t *part;
static unsigned denied_writes,denied_erases,map_count,unmap_count;
static uintptr_t owned[2];
static uint32_t data[1024];
static void stop(const char *s){printf("WCH FAIL %s\n",s);for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
#define CHECK(expr,msg) do {if(!(expr))stop(msg);}while(0)
static bool read_only(void*x,unsigned a,void*b,size_t n){
 (void)x;return part && a<REGION && n<=REGION-a && esp_partition_read(part,a,b,n)==ESP_OK;
}
static bool reject_write(void*x,unsigned a,const void*b,size_t n){(void)x;(void)a;(void)b;(void)n;++denied_writes;return false;}
static bool reject_erase(void*x,unsigned a,size_t n){(void)x;(void)a;(void)n;++denied_erases;return false;}
static bool mapped(uintptr_t va,unsigned pa){
 esp_paddr_t p=0;mmu_target_t target;
 return esp_mmu_vaddr_to_paddr((void*)va,&p,&target)==ESP_OK && p==pa && target==MMU_TARGET_FLASH0;
}
/* Two exact verified slot-to-page relations; no arbitrary mapping source
 * or writable alias. We never overwrite/unmap a mapping we do not own. */
static bool map_read_exec(void*x,unsigned off,uintptr_t va){
 (void)x;
 if(off>=2*PAGE || off%PAGE || va!=WILL_CODE_BASE+off)return false;
 unsigned i=off/PAGE;
 if(owned[i])return false;
 void*p=NULL;
 if(esp_mmu_map_virt(va,PA+off,PAGE,MMU_TARGET_FLASH0,MMU_MEM_CAP_EXEC|MMU_MEM_CAP_READ,0,&p)!=ESP_OK)return false;
 if((uintptr_t)p!=va||!mapped(va,PA+off)){CHECK(esp_mmu_unmap(p)==ESP_OK,"rollback map");return false;}
 owned[i]=va;++map_count;asm volatile("fence iorw,iorw; fence.i" ::: "memory");return true;
}
static bool unmap_read_exec(void*x,uintptr_t va){
 (void)x;
 if(va<WILL_CODE_BASE || va-WILL_CODE_BASE>=2*PAGE || va%PAGE)return false;
 unsigned i=(va-WILL_CODE_BASE)/PAGE;
 if(owned[i]!=va||!mapped(va,PA+i*PAGE)||esp_mmu_unmap((void*)va)!=ESP_OK)return false;
 owned[i]=0;++unmap_count;asm volatile("fence iorw,iorw; fence.i" ::: "memory");return true;
}
static void preflight(void){
 const esp_partition_t*g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
 CHECK(g&&g->address==0x2ec000&&g->size==PAGE&&!g->encrypted,"guard partition");
 uint8_t buf[512];
 for(unsigned off=0;off<PAGE;off+=sizeof buf){
  CHECK(esp_partition_read(g,off,buf,sizeof buf)==ESP_OK,"guard read");
  for(unsigned i=0;i<sizeof buf;i++)CHECK(!buf[i],"guard nonzero; no write permitted");
 }
 CHECK(!esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"will_p2_footer"),"scratch exists");
 CHECK(esp_partition_register_external(NULL,PA,REGION,"will_p2_footer",ESP_PARTITION_TYPE_DATA,0x40,&part)==ESP_OK,"external registration");
 CHECK(part&&part->address==PA&&part->size==REGION&&!part->encrypted&&!part->readonly&&part->erase_size==4096,"exact isolated partition");
 CHECK(will_wcode_footer_manifest_valid(&will_footer_manifest)&&will_pages.count==2,"manifest");
}
typedef uint32_t(*fn_t)(uintptr_t,uintptr_t,uintptr_t);
typedef struct {uint64_t us;uint32_t cycles;uint32_t sum;unsigned loops;} duration_t;
typedef struct {uint64_t us;uint32_t cycles;} stamp_t;
static stamp_t stamp(void){return (stamp_t){esp_timer_get_time(),esp_cpu_get_cycle_count()};}
static duration_t finish(stamp_t t,uint32_t sum,unsigned loops){
 stamp_t end=stamp();return (duration_t){end.us-t.us,end.cycles-t.cycles,sum,loops};
}
static void stats1(const char*phase,will_code_stats_t s){
 printf("WCH STAT %s faults=%"PRIu64" map_hits=%"PRIu64" flash_hits=%"PRIu64" downloads=%"PRIu64" bytes=%"PRIu64" recovered=%"PRIu64" writes=%"PRIu64" erases=%"PRIu64" quarantined=%u\n",phase,s.faults,s.mapping_hits,s.flash_hits,s.downloads,s.bytes,s.recovered,s.writes,s.erases,s.footer_quarantined);
 CHECK(!s.downloads&&!s.bytes&&!s.writes&&!s.erases&&!s.footer_quarantined,"storage modified/miss/quarantine");
}
static void emit(unsigned mode,unsigned round,duration_t total,duration_t body){
 printf("WCH SAMPLE mode=%u round=%u calls=%u total_us=%"PRIu64" total_cycles=%"PRIu32" body_us=%"PRIu64" body_cycles=%"PRIu32" checksum=%"PRIu32"\n",mode,round,total.loops,total.us,total.cycles,body.us,body.cycles,total.sum);
}
static void explicit(void){
 will_code_backend_t b={.read=read_only,.write=reject_write,.erase=reject_erase,.map_rx=map_read_exec,.unmap=unmap_read_exec,.mappings=32};
 will_status_t e=WILL_ERR_IO;
 will_code_space_t*s=will_wcode_open_footer_lru_lazy(&will_footer_manifest,b,64,&e);
 CHECK(s&&e==WILL_OK,"explicit footer verify");
 will_code_stats_t a=will_wcode_stats(s);stats1("EXPLICIT_SCAN",a);CHECK(a.recovered==2&&a.footer_live_slots==2,"exact cached pages");
 uintptr_t entry=0,helper=0;
 CHECK(will_wcode_resolve(&will_pages,100,1,&entry)==WILL_OK&&entry==WILL_CODE_BASE&&
 will_wcode_resolve(&will_pages,200,1,&helper)==WILL_OK&&helper==WILL_CODE_BASE+PAGE,"entry identity");
 will_wcode_loader_config_t c={.footer_manifest=&will_footer_manifest,.footer_read_only=true};
 CHECK(will_wcode_acquire_lazy(s,entry,&c)==WILL_OK&&will_wcode_acquire_lazy(s,helper,&c)==WILL_OK,"explicit prime");
 CHECK(((fn_t)entry)(21,0,0)==43,"explicit cold return");
 CHECK(will_wcode_release_page(s,helper)==WILL_OK&&will_wcode_release_page(s,entry)==WILL_OK,"prime release");
 a=will_wcode_stats(s);
 for(unsigned r=0;r<ROUNDS;r++)for(unsigned k=0;k<2;k++){
  unsigned mode=(r+k)&1u;will_code_hot_compare_set(mode==0);
  uint32_t checksum=0;stamp_t begin=stamp();
  for(unsigned i=0;i<N_CALL;i++){
   CHECK(will_wcode_acquire_lazy(s,entry,&c)==WILL_OK&&will_wcode_acquire_lazy(s,helper,&c)==WILL_OK,"warm acquire");
   uint32_t v=((fn_t)entry)(21,0,0);CHECK(v==43,"explicit result");checksum+=v;
   CHECK(will_wcode_release_page(s,helper)==WILL_OK&&will_wcode_release_page(s,entry)==WILL_OK,"warm release");
  }
  duration_t d=finish(begin,checksum,N_CALL);
  emit(mode,r,d,(duration_t){0});vTaskDelay(pdMS_TO_TICKS(10));
 }
 will_code_hot_compare_set(false);
 will_code_stats_t end=will_wcode_stats(s);stats1("EXPLICIT_HOT",end);
 CHECK(end.faults==a.faults&&end.mapping_hits-a.mapping_hits==(uint64_t)ROUNDS*2*N_CALL*2&&map_count==2&&denied_writes==0&&denied_erases==0,"explicit hot stats");
 CHECK(will_wcode_close(s)==WILL_OK&&unmap_count==map_count&&!owned[0]&&!owned[1],"explicit close");
}
typedef struct {duration_t body;uint64_t sample_us;uint32_t sample_cycles;} direct_measure_t;
static will_status_t direct_body(uintptr_t pc,void*state){
 direct_measure_t*d=state;uint32_t sum=0;
 will_code_stats_t before,after;unsigned h1=0,h2=0;
 stamp_t probe=stamp();
 if(!will_wcode_scope_snapshot(&before,&h1))return WILL_ERR_IO;
 duration_t a=finish(probe,0,0);
 stamp_t t=stamp();
 for(unsigned i=0;i<N_CALL;i++){uint32_t v=((fn_t)pc)(21,0,0);if(v!=43)return WILL_ERR_IO;sum+=v;}
 d->body=finish(t,sum,N_CALL);probe=stamp();
 if(!will_wcode_scope_snapshot(&after,&h2))return WILL_ERR_IO;
 duration_t b=finish(probe,0,0);
 d->sample_us=a.us+b.us;d->sample_cycles=a.cycles+b.cycles;
 if(h1||h2||before.faults!=after.faults||before.mapping_hits!=after.mapping_hits||
    before.flash_hits!=after.flash_hits||before.downloads!=after.downloads||before.bytes!=after.bytes||
    before.writes!=after.writes||before.erases!=after.erases)return WILL_ERR_IO;
 return WILL_OK;
}
static unsigned wrong_entered;
static will_status_t forbidden_body(uintptr_t pc,void*x){(void)pc;(void)x;++wrong_entered;return WILL_ERR_IO;}
static void rejects(void){
 will_code_stats_t stats;unsigned h;
 CHECK(!will_wcode_scope_snapshot(&stats,&h),"snapshot outside scope");
 will_code_manifest_t copy=will_pages;
 CHECK(will_wcode_execute_scope(&copy,100,1,1,forbidden_body,NULL)!=WILL_OK,"wrong manifest");
 CHECK(will_wcode_execute_scope(&will_pages,9999,1,1,forbidden_body,NULL)!=WILL_OK,"wrong entry");
 CHECK(will_wcode_execute_scope(&will_pages,100,2,1,forbidden_body,NULL)!=WILL_OK,"wrong version");
 CHECK(will_wcode_execute_scope(&will_pages,100,1,2,forbidden_body,NULL)!=WILL_OK,"wrong ABI");
 CHECK(!wrong_entered,"invalid body executed");puts("WCH BOUNDARY outside_snapshot=REJECTED invalid_manifest_id_version_abi=4 body_calls=0");
}
static StaticSemaphore_t race_start_storage,race_done_storage;
static SemaphoreHandle_t race_start,race_done;
static will_status_t race_scope,race_stop,race_evict;
static bool race_snapshot;
static void competitor(void*x){
 (void)x;
 if(xSemaphoreTake(race_start,pdMS_TO_TICKS(3000))!=pdTRUE){xSemaphoreGive(race_done);vTaskDelete(NULL);return;}
 will_code_stats_t stats;unsigned h;
 race_snapshot=will_wcode_scope_snapshot(&stats,&h);
 race_scope=will_wcode_execute_scope(&will_pages,100,1,1,forbidden_body,NULL);
 race_stop=will_wcode_stop(&data);
 race_evict=will_wcode_footer_evict_cached_page(1);
 xSemaphoreGive(race_done);vTaskDelete(NULL);
}
static will_status_t concurrent_body(uintptr_t pc,void*x){
 (void)x;
 if(((fn_t)pc)(21,0,0)!=43)return WILL_ERR_IO;
 xSemaphoreGive(race_start);
 if(xSemaphoreTake(race_done,pdMS_TO_TICKS(3000))!=pdTRUE)return WILL_ERR_TIMEOUT;
 if(race_scope!=WILL_ERR_BUSY||race_stop!=WILL_ERR_BUSY||race_evict!=WILL_ERR_BUSY||race_snapshot||wrong_entered)return WILL_ERR_IO;
 return ((fn_t)pc)(21,0,0)==43?WILL_OK:WILL_ERR_IO;
}
static void concurrency(void){
 race_start=xSemaphoreCreateBinaryStatic(&race_start_storage);race_done=xSemaphoreCreateBinaryStatic(&race_done_storage);
 race_scope=race_stop=race_evict=WILL_ERR_INVALID;race_snapshot=true;
 CHECK(xTaskCreate(competitor,"wcode_competitor",4096,NULL,3,NULL)==pdPASS,"competitor task");
 CHECK(will_wcode_execute_scope(&will_pages,100,1,1,concurrent_body,NULL)==WILL_OK,"concurrent scope preserved");
 puts("WCH BOUNDARY competitor_scope=BUSY stop=BUSY evict=BUSY snapshot=REJECTED crosspage_return=43");
}
typedef struct {uintptr_t args[3];uint32_t result;unsigned hardware;will_code_stats_t stats;} single_t;
static will_status_t direct_once(uintptr_t pc,void*param){
 single_t*x=param;x->result=((fn_t)pc)(x->args[0],x->args[1],x->args[2]);
 return will_wcode_scope_snapshot(&x->stats,&x->hardware)?WILL_OK:WILL_ERR_IO;
}
static void direct(void){
 will_wcode_loader_config_t c={.ctx=&data,.footer_manifest=&will_footer_manifest,.footer_read_only=true,.footer_lazy_blank_scan=true};
 CHECK(will_wcode_start_footer_lru_partition(&will_footer_manifest,&c,"will_p2_footer")==WILL_OK,"readonly trap open");
 will_code_stats_t s=will_wcode_fault_stats();stats1("DIRECT_SCAN",s);CHECK(s.recovered==2,"direct cached pages");
 rejects();
 single_t x={0};stamp_t t=stamp();
 CHECK(will_wcode_execute_scope(&will_pages,150,1,1,direct_once,&x)==WILL_OK&&x.result==UINT32_MAX,"untaken branch result");
 duration_t cold=finish(t,x.result,1);stats1("BRANCH_UNTAKEN",x.stats);
 printf("WCH BRANCH taken=0 us=%"PRIu64" cycles=%"PRIu32" hardware_faults=%u result=%"PRIu32"\n",cold.us,cold.cycles,x.hardware,x.result);
 CHECK(x.hardware==1&&x.stats.faults==1&&x.stats.flash_hits==1,"untaken must only map entry page");
 for(unsigned i=0;i<1024;i++)data[i]=i;
 x=(single_t){.args={(uintptr_t)data,1024,0}};t=stamp();
 CHECK(will_wcode_execute_scope(&will_pages,150,1,1,direct_once,&x)==WILL_OK&&x.result==1047552,"cross-page result");
 cold=finish(t,x.result,1);stats1("BRANCH_TAKEN",x.stats);
 printf("WCH BRANCH taken=1 us=%"PRIu64" cycles=%"PRIu32" hardware_faults=%u result=%"PRIu32"\n",cold.us,cold.cycles,x.hardware,x.result);
 /* scope_snapshot fault count is per scope; paging counters are cumulative. */
 CHECK(x.hardware==1&&x.stats.faults==2&&x.stats.flash_hits==2,"taken must map helper only");
 for(unsigned i=0;i<1024;i++)CHECK(data[i]==2*i,"cross-page data");
 concurrency();s=will_wcode_fault_stats();
 for(unsigned r=0;r<ROUNDS;r++){
  direct_measure_t measure={0};stamp_t begin=stamp();
  CHECK(will_wcode_execute_scope(&will_pages,100,1,1,direct_body,&measure)==WILL_OK,"warm scope");
  duration_t body=measure.body,total=finish(begin,body.sum,N_CALL);
  CHECK(body.sum==43*N_CALL&&body.loops==N_CALL,"direct checksum");
  printf("WCH SCOPE round=%u snapshot_us=%"PRIu64" snapshot_cycles=%"PRIu32" residual_us=%"PRIu64" residual_cycles=%"PRIu32" hot_faults=0 mapping_hits=0 downloads=0 stores=0 erases=0\n",
   r,measure.sample_us,measure.sample_cycles,total.us-body.us-measure.sample_us,total.cycles-body.cycles-measure.sample_cycles);
  vTaskDelay(pdMS_TO_TICKS(10));
  emit(2,r,total,body);vTaskDelay(pdMS_TO_TICKS(10));
 }
 will_code_stats_t end=will_wcode_fault_stats();stats1("DIRECT_HOT",end);CHECK(end.faults==s.faults,"unexpected hot fault");
 will_code_footer_storage_stats_t st={0};CHECK(will_wcode_footer_storage_stats(&st)&&!st.program_calls&&!st.erase_calls,"readonly physical mutation");
 CHECK(will_wcode_stop(&data)==WILL_OK,"trap close");
}
void app_main(void){
 setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 CHECK(mmu_ll_get_page_size(0)==MMU_PAGE_16KB,"actual MMU geometry");
 printf("WCH GEOMETRY config=%u hardware=%u entries=%u cpu_config=%u\n",
     (unsigned)CONFIG_MMU_PAGE_SIZE,(unsigned)mmu_ll_get_page_size(0),
     (unsigned)SOC_MMU_ENTRY_NUM,(unsigned)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
 puts("WCH READY manual=1 flash=readonly");
 char line[16];unsigned k=0;TickType_t last=xTaskGetTickCount();
 for(;;){int c=getchar();if(c==EOF){clearerr(stdin);TickType_t now=xTaskGetTickCount();if(now-last>=pdMS_TO_TICKS(1000)){printf("WCH GEOMETRY config=%u hardware=%u entries=%u cpu_config=%u\n",(unsigned)CONFIG_MMU_PAGE_SIZE,(unsigned)mmu_ll_get_page_size(0),(unsigned)SOC_MMU_ENTRY_NUM,(unsigned)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);puts("WCH READY manual=1 flash=readonly");last=now;}vTaskDelay(1);continue;}if(c=='\n'||c=='\r'){if(k){line[k]=0;break;}}else if(k+1<sizeof line)line[k++]=c;else stop("invalid command");}
 CHECK(!strcmp(line,"RUN"),"manual command");
 preflight();explicit();direct();puts("WCH PASS rows=90 explicit_calls=60000 direct_calls=30000 branch_faults=2 writes=0 erases=0");
 for(;;)vTaskDelay(pdMS_TO_TICKS(1000));
}
