/* Two independent, manually armed ESP32-C61; actual WCP and WDSM ownership.
 * No Flash service, nvs_flash_init, persistent pairing, or code cache. */
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/mm/pair_guard.h"
#include "code_bench.h"
#include "data_bench.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#if defined(CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE) || defined(CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION)
#error "pair verification is not allowed to modify Flash calibration data"
#endif
static will_runtime_t *rt;
static uintptr_t va;
static unsigned id;
static uint64_t epoch;
static uint8_t pmk[16],lmk[16],peer_mac[6];
static atomic_bool online;
static will_mem_ref_t ref;
static unsigned mul,add,done,mode;
static void stop(void){fflush(stdout);for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void line(char *s,size_t n){size_t k=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}
 if(c=='\n'||c=='\r'){if(k){s[k]=0;return;}continue;}if(k+1<n)s[k++]=c;else{puts("PAIR FAIL oversized command");stop();}}}
static bool dehex(const char *s,uint8_t *out,unsigned n){if(strlen(s)!=n*2)return false;
 for(unsigned i=0;i<n;i++){unsigned v;char a[3]={s[2*i],s[2*i+1],0};if(sscanf(a,"%2x",&v)!=1||strspn(a,"0123456789ABCDEFabcdef")!=2)return false;out[i]=(uint8_t)v;}return true;}
static void tick(will_wcp_t *net,uint64_t now,void *ctx){(void)net;(void)ctx;will_runtime_update(rt,now);
 bool live=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE && will_mem_peer_online(will_runtime_memory(rt));
 if(live && !atomic_exchange(&online,true)){printf("PAIR ONLINE node=%u\n",id);fflush(stdout);}
 if(!live && atomic_exchange(&online,false)){printf("PAIR OFFLINE node=%u\n",id);fflush(stdout);}}
static void owner(void *arg){(void)arg;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile) ||
 radio.profile.control.phy!=WILL_NET_HT20_72M2 || radio.profile.data.phy!=WILL_NET_HT20_72M2){puts("PAIR FAIL PHY profile");stop();}
 will_wcp_config_t net={.local_id=id,.secure=true,.epoch=epoch,.frame_limit=1470,.peer_count=1};
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 net.peers[0].id=3-id;net.peers[0].encrypted=true;memcpy(net.peers[0].mac,peer_mac,6);memcpy(net.peers[0].lmk,lmk,16);radio.peers[0]=net.peers[0];
 net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t config={.network=net,.master=1,.roster=3,.base=va,.page_size=4096,.job_priority=3,.peer_pages=true,.methods=kernel_data_methods,.method_count=1};
 if(!kernel_code_config(&config,id)){puts("PAIR FAIL kernel config");stop();}
 rt=will_runtime_open(&config);if(!rt){puts("PAIR FAIL runtime open");stop();}
 if(!will_mem_enable_peer_guarded(will_runtime_memory(rt))){puts("PAIR FAIL guard bind");stop();}
 printf("PAIR BOUND node=%u va=%08lx secure=1 frame=1470 phy=HT20_72.2\n",id,(unsigned long)va);fflush(stdout);
 while(will_wcp_espnow_step(will_runtime_transport(rt),tick,NULL)){}puts("PAIR FAIL transport stopped");stop();}
static void alloc_done(will_status_t status,will_page_id_t page,void *arg){(void)arg;
 printf("PAIR ALLOC node=%u status=%d page=%u va=%08lx gen=%lu\n",id,(int)status,(unsigned)page,(unsigned long)ref.address,(unsigned long)ref.generation);fflush(stdout);}
static void alloc_cb(will_runtime_t *r,void *arg){(void)arg;will_status_t rc=will_mem_alloc(will_runtime_memory(r),4096,&ref,5000,alloc_done,NULL);if(rc!=WILL_OK)alloc_done(rc,255,NULL);}
static void stats(will_runtime_t *r,void *arg){(void)arg;unsigned grants,revokes,cycles,l,s,rez;uintptr_t pc;bool writable;will_wdsm_peer_stats_t a={0};
 will_pair_guard_sample(&grants,&revokes,&cycles,&writable);will_pair_fault_sample(&l,&s,&rez,&pc);
 if(!will_wdsm_peer_stats(will_runtime_memory(r),&a)){puts("PAIR FAIL statistics");return;}
 printf("PAIR STAT node=%u acquired=%llu data_tx=%llu published=%llu taken=%llu frozen=%u fault_l=%u fault_s=%u retries=%u grants=%u revokes=%u writable=%u max_mask_cycles=%u\n",id,(unsigned long long)a.acquired,(unsigned long long)a.data_tx,(unsigned long long)a.published,(unsigned long long)a.taken,(unsigned)a.frozen,l,s,rez,grants,revokes,(unsigned)writable,cycles);if(mode>=4){unsigned sn,st,sc;will_pair_guard_sample_single(&sn,&st,&sc);
 printf("PAIR SINGLE node=%u snapshot_to_tx=%u staged_from_rx=%u scrub=%u\n",id,sn,st,sc);}
 will_runtime_owner_stats_t os={0};will_runtime_owner_stats(r,&os);
 printf("KOWNER node=%u calls=%llu max_gap_ms=%llu last_update_ms=%llu\n",id,(unsigned long long)os.calls,(unsigned long long)os.max_gap_ms,(unsigned long long)os.last_update_ms);
 will_wcp_stats_t wire;will_wcp_stats(will_runtime_transport(r),&wire);
 printf("KNET node=%u tx_frames=%llu rx_frames=%llu tx_bytes=%llu rx_bytes=%llu retries=%llu frag_retries=%llu mac_fail=%llu rx_drop=%llu auth_fail=%llu rejected=%llu timeout=%llu\n",id,(unsigned long long)wire.tx_frames,(unsigned long long)wire.rx_frames,(unsigned long long)wire.tx_bytes,(unsigned long long)wire.rx_bytes,(unsigned long long)wire.retries,(unsigned long long)wire.fragment_retries,(unsigned long long)wire.mac_failed,(unsigned long long)wire.rx_dropped,(unsigned long long)wire.auth_failed,(unsigned long long)wire.rejected,(unsigned long long)wire.timeouts);
 fflush(stdout);}
typedef struct {unsigned op,n,errors,sum,hash;} job_t;
static unsigned hashadd(unsigned h,unsigned x){return (h^x)*16777619u;}
static void application(void *pointer,uint32_t len,void *ctx){job_t *j=ctx;volatile uint32_t *v=pointer;uint32_t seen[32]={0};j->hash=2166136261u;
 if((uintptr_t)pointer!=va || len!=4096){j->errors++;return;}
 for(unsigned i=0;i<1024;i++){unsigned x=0;
 if(j->op==1||j->op==6){x=(mul*i+add)&1023u;v[i]=x;}
 else if(j->op==2){x=v[i];if(x>=1024 || (seen[(x&1023u)/32]&(1u<<(x%32))))j->errors++;else seen[x/32]|=1u<<(x%32);
 x*=2;v[i]=x;}
 else if(j->op==4){x=v[i];if(x>2046u||(x&1u)||(seen[(x/2u)/32]&(1u<<((x/2u)%32))))j->errors++;else seen[(x/2u)/32]|=1u<<((x/2u)%32);}
 else{x=v[i];if(x!=2u*((mul*i+add)&1023u))j->errors++;}
 j->sum+=x;j->hash=hashadd(j->hash,x);j->n++;}
}
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 va=will_pair_guard_prepare();if(!va){puts("PAIR FAIL reservation/CSR geometry");stop();}
 printf("PAIR READY va=%08lx mmu=16384 manual=1\n",(unsigned long)va);
 char cmd[200],mac_s[13],pmk_s[33],lmk_s[33],trailer;unsigned long long e;
 line(cmd,sizeof(cmd));if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %u %c",&id,mac_s,pmk_s,lmk_s,&e,&mode,&trailer)!=6 || id<1 || id>2 || !e ||
 !dehex(mac_s,peer_mac,6) || !dehex(pmk_s,pmk,16) || !dehex(lmk_s,lmk,16) || !will_pair_guard_mode(mode)){puts("PAIR FAIL arming");stop();}
 memset(cmd,0,sizeof(cmd));memset(pmk_s,0,sizeof(pmk_s));memset(lmk_s,0,sizeof(lmk_s));epoch=e;
 printf("PAIR MODE value=%u\n",mode);
 if(id==1){const unsigned seed=esp_random();mul=((seed>>10)&1023u)|1;add=seed&1023u;}
 if(xTaskCreate(owner,"will_pair_owner",12288,NULL,5,NULL)!=pdPASS){puts("PAIR FAIL owner launch");stop();}
 for(;;){line(cmd,sizeof(cmd));if(!atomic_load(&online)){puts("PAIR WAIT offline");continue;}
 if(!strcmp(cmd,"STAT")){if(will_runtime_post(rt,stats,NULL)!=WILL_OK)puts("PAIR FAIL stats queue");continue;}
 if(id==1&&!strcmp(cmd,"ALLOC")&&!ref.generation){if(will_runtime_post(rt,alloc_cb,NULL)!=WILL_OK)puts("PAIR FAIL alloc queue");continue;}
 unsigned cm,cs,cg;if(sscanf(cmd,"NESTCOLD %u %u %u %c",&cm,&cs,&cg,&trailer)==3){
 if(id!=2||cm>1||cs!=1||!cg||done<1){puts("PAIR FAIL nested phase");stop();}
 if(!will_kernel_code_nested(rt,cm,cs,(will_mem_ref_t){.address=va,.generation=cg})){puts("PAIR FAIL nested code");stop();}
 continue;}
 if(kernel_code_command(rt,id,cmd)||kernel_data_command(rt,id,cmd))continue;
 unsigned op,g;if(sscanf(cmd,"DO %u %u %c",&op,&g,&trailer)!=2 || !g ||
 !((id==1&&done==0&&op==1)||(id==2&&done==0&&op==2)||(id==1&&done==1&&op==3)||(id==2&&done>=1&&op==4)||(id==1&&done>=2&&(op==5||op==6)))){puts("PAIR FAIL phase");continue;}
 if(id==1 && (ref.address!=va || ref.generation!=g)){puts("PAIR FAIL ref");continue;}
 will_mem_ref_t live={.address=va,.generation=g};unsigned l0,s0,r0,l1,s1,r1;uintptr_t pc;
 will_pair_fault_sample(&l0,&s0,&r0,&pc);int64_t t=esp_timer_get_time();job_t j={.op=op};
 will_status_t rc=will_vmem_run(will_runtime_memory(rt),live,10000,application,&j);
 t=esp_timer_get_time()-t;will_pair_fault_sample(&l1,&s1,&r1,&pc);
 printf("PAIR STEP node=%u op=%u status=%d n=%u errors=%u sum=%u hash=%08x loads=%u stores=%u restores=%u pc=%08lx us=%lld\n",id,op,(int)rc,j.n,j.errors,j.sum,j.hash,l1-l0,s1-s0,r1-r0,(unsigned long)pc,(long long)t);
 if(rc!=WILL_OK || j.n!=1024 || j.errors || j.sum!=((op==1||op==6)?523776:1047552) || r1-r0!=(((mode==3&&op==1)||op==6)?0:1)){puts("PAIR FAIL application");stop();}done++;}
}
