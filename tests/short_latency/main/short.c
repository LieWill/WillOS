/* Two-node short-path benchmark. Manual pairing in RAM. No test or Flash
 * storage on boot; no serial writes on either measured critical path. */
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/short_trace.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <inttypes.h>
#if defined(CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE) || defined(CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION)
#error Test devices must not write calibration flash
#endif
bool st_prepare(void);void st_arm(void);void st_stop(void);void st_dump(void);
static unsigned node,policy;
static uint8_t pmk[16],lmk[16],peer[6]; static uint64_t epoch;
static will_runtime_t* rt;
static StaticSemaphore_t sem_mem;static SemaphoreHandle_t sem;
static atomic_bool up;
static will_mem_ref_t ref;
static const uintptr_t base=0x10000000;
static const uint32_t expected=0x51a31c4fu;
static uint32_t result,want,serial_no,echo_ticket;
static bool echo_wait; /* only the WCP owner accesses the outstanding ticket */
static volatile uint32_t action_value;
static bool is_echo; static will_status_t rc;
static will_wcp_trace_t nettrace;
static void line(char*s,size_t n){size_t i=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}if(c=='\n'||c=='\r'){if(i){s[i]=0;return;}}else if(i+1<n)s[i++]=c;else{puts("ST FAIL line");abort();}}}
static bool hex(const char*s,uint8_t*out,unsigned n){if(strlen(s)!=2*n||strspn(s,"0123456789abcdefABCDEF")!=2*n)return false;for(unsigned i=0;i<n;i++){unsigned v;char b[3]={s[2*i],s[2*i+1],0};if(sscanf(b,"%2x",&v)!=1)return false;out[i]=v;}return true;}
static void tick(will_wcp_t*w,uint64_t now,void*ctx){(void)w;(void)ctx;WST(WST_TICK,0,0,0);will_runtime_update(rt,now);bool a=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE && will_mem_peer_online(will_runtime_memory(rt));if(a!=atomic_exchange(&up,a))printf("ST STATE %u %u\n",node,a);}
static void done(will_status_t s,void*ctx){(void)ctx;rc=s;WST(WST_FINISH,0,serial_no,rc);xSemaphoreGive(sem);}
static bool echo(will_wcp_t*w,const will_wcp_message_t*m,void*ctx){(void)ctx;
 if(m->length!=4||m->peer!=3-node||!m->transaction)return false;
 if(m->type==WILL_WCP_ECHO && node==1){
  uint32_t payload;memcpy(&payload,m->data,4);if(payload!=m->transaction)return false;
  WST(WST_BUS,WILL_WCP_ECHO,m->transaction,0);
  const will_wcp_options_t o={WILL_WCP_P0,true,m->transaction};
  bool accepted=will_wcp_send(w,m->peer,WILL_WCP_ECHO_REPLY,&payload,4,&o,NULL,NULL,NULL)==WILL_WCP_OK;
  if(accepted && (will_st_mode()&4u))will_wcp_response_queued(w);
  return accepted;
 }
 if(m->type==WILL_WCP_ECHO_REPLY && node==2 && is_echo && echo_wait && m->transaction==want){
   memcpy(&result,m->data,4);
   if(result!=want) return false;
   /* Confirm only this peer's authenticated, validated reply to our outstanding
    * request, not an arbitrary matching wire number. The second independent
    * response ticket is still acknowledged by WCP and retried on loss. */
   if(will_st_mode()&4u) {
     unsigned disposition=!will_wcp_ticket_pending(w,echo_ticket)?2u:
                          will_wcp_confirm(w,echo_ticket)?1u:0u;
     WST(WST_LINK,WILL_WCP_ECHO_REPLY,m->transaction,disposition);
   }
   echo_wait=false;echo_ticket=0;done(WILL_OK,NULL);return true;
 }return false;}
static void owner(void*x){(void)x;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile)||radio.profile.control.phy!=WILL_NET_HT20_72M2||radio.profile.data.phy!=WILL_NET_HT20_72M2){puts("ST FAIL PHY");vTaskDelete(NULL);return;}
 will_wcp_config_t net={.local_id=node,.epoch=epoch,.secure=true,.frame_limit=1470,.peer_count=1};
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 net.peers[0].id=3-node;net.peers[0].encrypted=true;memcpy(net.peers[0].mac,peer,6);memcpy(net.peers[0].lmk,lmk,16);radio.peers[0]=net.peers[0];net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t c={.network=net,.master=1,.roster=3,.base=base,.page_size=4096,.job_priority=3,.peer_pages=true};
 rt=will_runtime_open(&c);if(!rt){puts("ST FAIL runtime");vTaskDelete(NULL);return;}
 will_wcp_t*w=will_runtime_transport(rt);
 if(!will_wcp_trace_attach(w,&nettrace)||!will_wcp_register(w,WILL_WCP_ECHO,echo,NULL)||!will_wcp_register(w,WILL_WCP_ECHO_REPLY,echo,NULL)){puts("ST FAIL trace");vTaskDelete(NULL);return;}
 printf("ST BOUND node=%u phy=HT20_72.2 cw=%u dw=%u secure=1 credit=%u policy=%u hz=%u\n",node,radio.profile.control.window,radio.profile.data.window,net.credit_wait,policy,configTICK_RATE_HZ);
 for(;;){bool ok=policy==1?will_wcp_espnow_step(w,tick,NULL):will_wcp_espnow_until(w,tick,NULL,will_runtime_prepare_wait(rt));if(!ok){puts("ST FAIL transport");vTaskDelete(NULL);return;}}
}
static void alloc_done(will_status_t s,will_page_id_t page,void*ctx){(void)ctx;if(!s)s=will_mem_write(will_runtime_memory(rt),ref,0,&expected,4);printf("ST PAGE %d %lu %lu\n",s,(unsigned long)page,(unsigned long)ref.generation);xSemaphoreGive(sem);}
static void alloc_post(will_runtime_t*r,void*x){(void)x;will_status_t s=will_mem_alloc(will_runtime_memory(r),4096,&ref,5000,alloc_done,NULL);if(s)alloc_done(s,0,NULL);}
static void issue(will_runtime_t*r,void*x){(void)x;WST(WST_OWNER,0,serial_no,0);will_status_t s;
 if(is_echo){echo_wait=true;echo_ticket=0;will_wcp_options_t o={WILL_WCP_P0,true,want};s=will_wcp_send(will_runtime_transport(r),1,WILL_WCP_ECHO,&want,4,&o,NULL,NULL,&echo_ticket)==WILL_WCP_OK?WILL_OK:WILL_ERR_BUSY;}
 else s=will_mem_fetch(will_runtime_memory(r),ref,0,&result,4,3000,done,NULL);
 if(s!=WILL_OK){echo_wait=false;done(s,NULL);}}
static void stat(will_runtime_t*r,void*x){(void)x;will_wcp_stats_t s;will_wcp_stats(will_runtime_transport(r),&s);will_wcp_espnow_diag_t d={0};will_wcp_espnow_diag_sample(&d);
 printf("ST STATS tx=%llu rx=%llu retries=%llu timeout_retry=%lu fast_retry=%lu mac_fail=%llu auth_fail=%llu rxdrop=%llu win_us=%llu winbusy=%lu sdk_busy=%lu ht20=%lu cb_mcs7=%lu txpend=%d\n",(unsigned long long)s.tx_frames,(unsigned long long)s.rx_frames,(unsigned long long)s.retries,(unsigned long)nettrace.retry_deadline_single,(unsigned long)nettrace.retry_fast,(unsigned long long)s.mac_failed,(unsigned long long)s.auth_failed,(unsigned long long)s.rx_dropped,(unsigned long long)d.window_blocked_us,(unsigned long)d.window_busy,(unsigned long)d.sdk_busy,(unsigned long)d.rx_ht20_sgi7,(unsigned long)d.cb_mcs7_sgi,(int)d.pending);xSemaphoreGive(sem);}
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 if(!st_prepare()){puts("ST FAIL recorder");return;}sem=xSemaphoreCreateBinaryStatic(&sem_mem);
 char cmd[190],ms[13],ps[33],ls[33],extra;unsigned long long ep;
 puts("ST READY manual=1 flash=none");line(cmd,sizeof cmd);
 if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %u %c",&node,ms,ps,ls,&ep,&policy,&extra)!=6||node<1||node>2||!ep||policy>1||!hex(ms,peer,6)||!hex(ps,pmk,16)||!hex(ls,lmk,16)){puts("ST FAIL arming");return;}
 memset(cmd,0,sizeof cmd);memset(ps,0,sizeof ps);memset(ls,0,sizeof ls);epoch=ep;
 if(xTaskCreate(owner,"short_owner",12288,NULL,5,NULL)!=pdPASS)return;
 for(;;){line(cmd,sizeof cmd);if(!atomic_load(&up)){puts("ST WAIT");continue;}
  unsigned pg,gen,num,gap,trace;char kind;
  unsigned flags;
  if(sscanf(cmd,"TUNE %u %c",&flags,&extra)==1 && flags<8) {will_st_set(flags);printf("ST TUNE %u\n",flags);}
  else if(!strcmp(cmd,"INIT")&&node==1){if(!ref.generation&&will_runtime_post(rt,alloc_post,NULL)==WILL_OK){if(xSemaphoreTake(sem,pdMS_TO_TICKS(6500))!=pdTRUE)return;}else puts("ST FAIL INIT");}
  else if(!strcmp(cmd,"STAT")){if(will_runtime_post(rt,stat,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(4500))!=pdTRUE)return;}
  else if(!strcmp(cmd,"ARM")){st_arm();puts("ST ARMED");}
  else if(!strcmp(cmd,"STOP")){st_stop();puts("ST STOPPED");}
  else if(!strcmp(cmd,"DUMP"))st_dump();
  else if(node==2 && sscanf(cmd,"BENCH %c %u %u %u %u %u %c",&kind,&pg,&gen,&num,&gap,&trace,&extra)==6&&(kind=='E'||kind=='F')&&pg<256&&gen&&num&&num<=64&&gap<=30&&trace<=1){
    ref=(will_mem_ref_t){.address=base+4096u*pg,.generation=gen};is_echo=kind=='E';if(trace)st_arm();uint32_t widths[64];unsigned ok=0;
    for(unsigned i=0;i<num;++i){result=0;rc=WILL_ERR_TIMEOUT;++serial_no;want=0x60000000u+serial_no;
       WST(WST_BEGIN,0,serial_no,0);
       UBaseType_t normal=uxTaskPriorityGet(NULL);
       bool urgent=(will_st_mode()&1u)!=0;
       if(urgent)vTaskPrioritySet(NULL,6);
       uint32_t t0=will_st_time();WSTAT(WST_APP,is_echo?WILL_WCP_ECHO:WILL_WCP_MEM_FETCH,serial_no,0,t0);
       if(will_runtime_post(rt,issue,NULL)!=WILL_OK || xSemaphoreTake(sem,pdMS_TO_TICKS(4000))!=pdTRUE){puts("ST FAIL completion unknown");return;}
       uint32_t end=will_st_time();WSTAT(WST_RESUME,0,serial_no,rc,end);widths[i]=end-t0;
       /* T9 = resumed. T10 additionally proves useful application work ran
        * before normal priority is restored; never boost arbitrary user code. */
       bool valid=rc==WILL_OK && result==(is_echo?want:expected);
       if(valid)action_value=result; /* bounded control output, not a physical actuator */
       WST(WST_ACTION,0,serial_no,valid);
       if(urgent)vTaskPrioritySet(NULL,normal);
       if(!valid){printf("ST FAIL value rc=%d index=%u\n",rc,i);return;}++ok;
       if(gap)vTaskDelay(pdMS_TO_TICKS(gap));
    }st_stop();for(unsigned i=0;i<num;++i)printf("S %lu %lu\n",(unsigned long)(serial_no-num+1+i),(unsigned long)widths[i]);
    printf("ST DONE n=%u ok=%u gap=%u detail=%u\n",num,ok,gap,trace);
  }else puts("ST FAIL unknown");
 }
}
