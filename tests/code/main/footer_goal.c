/* Single-board opt-in integration fixture. Only four previously verified blank
 * slots within a specifically approved scratch range are writable. No erase. */
#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/footer.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
extern const will_code_manifest_t will_pages;
#define IMAGE(N) extern const uint8_t image##N[] asm("_binary_page_" #N "_bin_start")
IMAGE(1);IMAGE(2);IMAGE(3);IMAGE(4);IMAGE(5);
static const uint8_t *images[]={image1,image2,image3,image4,image5};
enum { BASE=0x440000, OFFSET=0x40000, SLOTS=4, BYTES=SLOTS*16384 };
static const esp_partition_t *part;
static unsigned writes,erases,bytes,prev_writes,prev_bytes,prev_erases;
static void sample(void) {
 will_code_footer_storage_stats_t p={0};
 if(will_wcode_footer_storage_stats(&p)) {
    writes=prev_writes+p.program_calls;bytes=prev_bytes+p.program_bytes;erases=prev_erases+p.erase_calls;
 }
}
static bool filled(const esp_partition_t*p,unsigned a,unsigned n,unsigned v){
 uint8_t b[512];for(unsigned k=0;k<n;k+=sizeof b){if(esp_partition_read(p,a+k,b,sizeof b)!=ESP_OK)return false;
 for(unsigned i=0;i<sizeof b;i++)if(b[i]!=v)return false;}return true;
}
static will_status_t pull(void *ctx,const will_code_page_t*p,unsigned off,void*dst,unsigned n){
 (void)ctx;if(!p->unit.id||p->unit.id>5||off>p->unit.byte_size||n>p->unit.byte_size-off)return WILL_ERR_INVALID;
 memcpy(dst,images[p->unit.id-1]+off,n);return WILL_OK;
}
static void idle(void){for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void statrow(const char*s,uint64_t t,will_code_stats_t a){
 sample();
 printf("SWARM_FOOTER %s us=%llu faults=%llu downloads=%llu flash=%llu logical_writes=%llu physical_writes=%u bytes=%u erases=%u recovered=%llu quarantined=%u scan_us=%llu pull_us=%llu commit_us=%llu write_us=%llu footer_read_us=%llu map_us=%llu\n",s,t,a.faults,a.downloads,a.flash_hits,a.writes,writes,bytes,erases,a.recovered,a.footer_quarantined,a.footer_scan_us,a.pull_us,a.commit_us,a.write_us,a.footer_read_us,a.map_us);
}
static bool call(unsigned id,unsigned expected,unsigned reps){for(unsigned i=0;i<reps;i++){uint32_t value=0;
 if(will_wcode_run(id,1,21,0,0,&value)!=WILL_OK||value!=expected)return false;}return true;}
static const will_wcode_loader_config_t c={.pull=pull,.ctx=&part};
static bool start(void){
 return will_wcode_start_footer_partition(&will_pages,&c,"will_code16",OFFSET,SLOTS,false)==WILL_OK;
}
static bool run(void){
 if(will_pages.count!=5)return false;
 /* Invalid labels, wrong physical range or erasing fixture are impossible
  * to represent as an accepted bound region. No write before valid start. */
 if(will_wcode_start_footer_partition(&will_pages,&c,"will_trap16",0,SLOTS,false)!=WILL_ERR_INVALID ||
    will_wcode_start_footer_partition(&will_pages,&c,"will_code16",OFFSET+16384,SLOTS,false)!=WILL_ERR_INVALID ||
    will_wcode_start_footer_partition(&will_pages,&c,"will_code16",OFFSET,SLOTS,true)!=WILL_ERR_INVALID)return false;
 puts("SWARM_FOOTER BIND_REJECT bad_label=1 bad_offset=1 erase=1");
 for(unsigned i=0;i<5;i++)if(will_pages.pages[i].unit.byte_size!=16252||
    !will_wcode_page_matches_digest(&will_pages.pages[i],images[i],16252))return false;
 uint64_t t=esp_timer_get_time();if(!start())return false;
 statrow("START",esp_timer_get_time()-t,will_wcode_fault_stats());
 t=esp_timer_get_time();if(!call(100,43,1))return false;
 will_code_stats_t c=will_wcode_fault_stats();statrow("COLD2",esp_timer_get_time()-t,c);
 if(c.downloads!=2||c.faults!=2||writes!=8||bytes!=2*16384||erases)return false;
 t=esp_timer_get_time();if(!call(100,43,1000))return false;
 will_code_stats_t h=will_wcode_fault_stats();statrow("HOT1000",esp_timer_get_time()-t,h);
 if(h.faults!=2||h.downloads!=2||writes!=8||erases)return false;
 t=esp_timer_get_time();if(!call(300,23,1)||!call(400,24,1))return false;
 will_code_stats_t f=will_wcode_fault_stats();statrow("FILL4",esp_timer_get_time()-t,f);
 if(f.faults!=4||f.downloads!=4||writes!=16||bytes!=4*16384||erases)return false;
 uint32_t sentinel=0xfeedbeef;t=esp_timer_get_time();will_status_t busy=will_wcode_run(500,1,21,0,0,&sentinel);
 sample();printf("SWARM_FOOTER FULL status=%d expect=%d sentinel=%08lx us=%llu writes=%u\n",busy,WILL_ERR_BUSY,(unsigned long)sentinel,(uint64_t)esp_timer_get_time()-t,writes);
 if(busy!=WILL_ERR_BUSY||sentinel!=0xfeedbeef||writes!=16||erases||!call(100,43,1))return false;
 if(will_wcode_stop(&part)!=WILL_OK)return false;
 prev_writes=writes;prev_bytes=bytes;prev_erases=erases;
 t=esp_timer_get_time();if(!start())return false;
 will_code_stats_t r=will_wcode_fault_stats();statrow("SCAN4",esp_timer_get_time()-t,r);
 if(r.recovered!=4||r.footer_quarantined||r.downloads||r.faults||writes!=16||erases)return false;
 t=esp_timer_get_time();if(!call(100,43,1)||!call(300,23,1)||!call(400,24,1))return false;
 r=will_wcode_fault_stats();statrow("REOPEN4",esp_timer_get_time()-t,r);
 if(r.recovered!=4||r.flash_hits!=4||r.downloads||r.faults!=4||writes!=16||erases)return false;
 if(will_wcode_stop(&part)!=WILL_OK)return false;
 puts("SWARM_FOOTER PASS full_payload=16252 stored=4 value=43,23,24 busy=1 erases=0");
 return true;
}
void app_main(void){
 setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"will_code16");
 const esp_partition_t*g=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"will_trap16");
 if(!g||g->address!=0x2ec000||g->size!=16384||g->encrypted||!filled(g,0,16384,0)){puts("SWARM_FOOTER FAIL guard");idle();}
 if(!part||part->address!=0x400000||part->size!=0x100000||part->encrypted||part->readonly){puts("SWARM_FOOTER FAIL partition");idle();}
 if(!filled(part,OFFSET,BYTES,255)){puts("SWARM_FOOTER SEALED READY scratch not pristine; no RUN accepted");idle();}
 puts("SWARM_FOOTER READY scratch=0x440000..0x450000");
 char line[16];unsigned n=0;
 for(;;){int ch=getchar();if(ch==EOF){clearerr(stdin);vTaskDelay(1);continue;}if(ch=='\n'||ch=='\r'){if(n)break;continue;}if(n+1>=sizeof line){puts("SWARM_FOOTER FAIL command");idle();}line[n++]=ch;}
 line[n]=0;if(strcmp(line,"RUN")||!run()){puts("SWARM_FOOTER FAIL");idle();}
 puts("SWARM_FOOTER SEALED READY completed; no RUN accepted");idle();
}
