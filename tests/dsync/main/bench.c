/* Two-node short-path benchmark. Manual pairing in RAM. No test or Flash
 * storage on boot; no serial writes on either measured critical path. */
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/runtime/sync.h"
#include "willos/dsync/dsync.h"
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
static atomic_bool up, runtime_ready;
static will_mem_ref_t ref;
static const uintptr_t base=0x10000000;


static will_wcp_trace_t nettrace;
static void line(char*s,size_t n){size_t i=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}if(c=='\n'||c=='\r'){if(i){s[i]=0;return;}}else if(i+1<n)s[i++]=c;else{puts("ST FAIL line");abort();}}}
static bool hex(const char*s,uint8_t*out,unsigned n){if(strlen(s)!=2*n||strspn(s,"0123456789abcdefABCDEF")!=2*n)return false;for(unsigned i=0;i<n;i++){unsigned v;char b[3]={s[2*i],s[2*i+1],0};if(sscanf(b,"%2x",&v)!=1)return false;out[i]=v;}return true;}
static void tick(will_wcp_t*w,uint64_t now,void*ctx){(void)w;(void)ctx;WST(WST_TICK,0,0,0);will_runtime_update(rt,now);bool a=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE && will_mem_peer_online(will_runtime_memory(rt));if(a!=atomic_exchange(&up,a))printf("ST STATE %u %u\n",node,a);}
static void owner(void*x){(void)x;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile)||radio.profile.control.phy!=WILL_NET_HT20_72M2||radio.profile.data.phy!=WILL_NET_HT20_72M2){puts("ST FAIL PHY");vTaskDelete(NULL);return;}
 will_wcp_config_t net={.local_id=node,.epoch=epoch,.secure=true,.frame_limit=1470,.peer_count=1};
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 net.peers[0].id=3-node;net.peers[0].encrypted=true;memcpy(net.peers[0].mac,peer,6);memcpy(net.peers[0].lmk,lmk,16);radio.peers[0]=net.peers[0];net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t c={.network=net,.master=1,.roster=3,.base=base,.page_size=4096,.job_priority=3,.peer_pages=true,.enable_sync=true};
 rt=will_runtime_open(&c);if(!rt){puts("ST FAIL runtime");vTaskDelete(NULL);return;}
 will_wcp_t*w=will_runtime_transport(rt);
 if(!will_runtime_sync(rt)||!will_wcp_trace_attach(w,&nettrace)){puts("ST FAIL sync");vTaskDelete(NULL);return;}
 will_st_set(2);atomic_store(&runtime_ready,true);printf("ST RTREADY %u\n",node);
 printf("ST BOUND node=%u phy=HT20_72.2 cw=%u dw=%u secure=1 credit=%u policy=%u hz=%u\n",node,radio.profile.control.window,radio.profile.data.window,net.credit_wait,policy,configTICK_RATE_HZ);
 for(;;){bool ok=policy==1?will_wcp_espnow_step(w,tick,NULL):will_wcp_espnow_until(w,tick,NULL,will_runtime_prepare_wait(rt));if(!ok){puts("ST FAIL transport");vTaskDelete(NULL);return;}}
}
/* Manual fixture only. Drop a committed result before it leaves the owner.
 * This deliberately models absent application reply, not physical RF loss. */
static atomic_bool drop_next;
typedef struct {uint16_t obj;uint8_t lane,code,phase;uint32_t seq;uint64_t time;} sample_t;
static sample_t trace[1024];
static unsigned marks;
static atomic_bool tracing;
static void mark(const will_dsync_result_t*r,unsigned phase){
 if(atomic_load(&tracing)&&marks<1024)trace[marks++]=(sample_t){.obj=r->ref.object,.lane=r->lane,.code=r->status,.phase=phase,.seq=r->seq,.time=esp_timer_get_time()};
}
bool will_dsync_test_drop_result(const will_dsync_result_t*r){
 (void)r;return atomic_exchange(&drop_next,false);
}
void will_dsync_test_commit(const will_dsync_result_t*r){mark(r,1);}
void will_dsync_test_received(const will_dsync_result_t*r){mark(r,2);}
static void trace_action(will_runtime_t*r,void*x){
 (void)r; if(x){marks=0;atomic_store(&tracing,true);}
 else atomic_store(&tracing,false);
 xSemaphoreGive(sem);
}
static void peer_status_action(will_runtime_t*r,void*x){
 (void)x;will_wcp_node_status_t st={0};
 bool valid=will_wcp_node_status(will_runtime_transport(r),3-node,&st);
 printf("ST PEER %u %"PRIu64"\n",valid&&st.online,st.epoch);xSemaphoreGive(sem);
}
static unsigned opt_mode, opt_tag;
static void opt_action(will_runtime_t*r,void*x){
 (void)x;will_dsync_t*sync=will_runtime_sync(r);
 will_dsync_short_ack(sync,opt_mode!=0);
 printf("ST OPT %u %u\n",opt_tag,opt_mode);xSemaphoreGive(sem);
}
static void measure_action(will_runtime_t*r,void*x){
 (void)x;will_dsync_short_ack_stats_t ack={0};
 will_dsync_short_ack_stats(will_runtime_sync(r),&ack);
 will_wcp_stats_t st={0};will_wcp_stats(will_runtime_transport(r),&st);
 will_wcp_espnow_diag_t diag={0};will_wcp_espnow_diag_sample(&diag);
 printf("ST STAT %u sup=%"PRIu64" conf=%"PRIu64" tx=%"PRIu64" rx=%"PRIu64" retry=%"PRIu64" rto=%lu fast=%lu auth=%"PRIu64" drop=%"PRIu64" macfail=%"PRIu64" busy=%lu sdkbusy=%lu\n",
   opt_tag,ack.suppressed,ack.confirmed,st.tx_frames,st.rx_frames,st.retries,(unsigned long)nettrace.retry_deadline_single,(unsigned long)nettrace.retry_fast,
   st.auth_failed,st.rx_dropped,st.mac_failed,(unsigned long)diag.window_busy,(unsigned long)diag.sdk_busy);
 xSemaphoreGive(sem);
}
static uint64_t incarnation;
static const char*status_name(will_dsync_status_t s){
 switch(s) {
#define CASE(n) case WILL_DSYNC_##n:return #n
 CASE(READY);CASE(SIGNALLED);CASE(GRANTED);CASE(RELEASED);CASE(QUEUED);CASE(BUSY);
 CASE(CANCELLED);CASE(STALE);CASE(UNKNOWN);CASE(OWNERDEAD);CASE(INVALID);CASE(RETIRED);
#undef CASE
 default:return "BAD";
 }
}
static will_dsync_ref_t id(unsigned n){return (will_dsync_ref_t){.home=1,.object=n,.generation=incarnation};}
static void define_objects(will_runtime_t*r,void*x) {
 (void)x;
 will_dsync_t*s=will_runtime_sync(r);bool ok=s!=NULL;
 for(unsigned i=1;i<=4 && ok;++i)ok=will_dsync_define(s,id(i),i&1);
 printf("ST DEFINE %u\n",ok);xSemaphoreGive(sem);
}
/* Single serial control task, independent of one application worker. */
typedef struct {unsigned tag,obj,lane,seq,op,timeout,urgent,num;uint64_t value,marker;} job_t;
static job_t job;
static atomic_bool working;
static volatile uint64_t last_action;
static will_status_t exchange(const job_t*j,will_dsync_result_t*out,uint64_t *u){
 will_dsync_request_t q={.ref=id(j->obj),.lane=j->lane,.seq=j->seq,.op=j->op,.value=j->value,.marker=j->marker};
 uint64_t begin=esp_timer_get_time();
 will_status_t rc=will_sync_call(rt,&q,j->timeout,out);
 *u=esp_timer_get_time()-begin;
 /* bounded worker task action, not just network delivery */
 if(rc==WILL_OK)last_action=out->value;
 return rc;
}
static void worker(void*x){
 (void)x;job_t j=job;unsigned original=uxTaskPriorityGet(NULL);
 if(j.urgent)vTaskPrioritySet(NULL,6);
 if(!j.num){
  will_dsync_result_t out={.status=WILL_DSYNC_UNKNOWN};uint64_t us;
  will_status_t rc=exchange(&j,&out,&us);
  uint64_t when=esp_timer_get_time();
  if(j.urgent)vTaskPrioritySet(NULL,original);
  atomic_store(&working,false);
  printf("ST RETURN %u %d %s %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64"\n",j.tag,rc,status_name(out.status),out.value,out.marker,us,when);
  vTaskDelete(NULL);return;
 }
 uint64_t dur[2][64],end[2][64],answer=0;uint32_t seqs[2][64];unsigned phases=j.obj&1?2:1,done=0;
 for(unsigned i=0;i<j.num;++i){
  for(unsigned p=0;p<phases;++p){
   j.seq+=i||p?1:0;j.op=j.obj&1?(p?WILL_DSYNC_UNLOCK:WILL_DSYNC_LOCK):WILL_DSYNC_SIGNAL;
   j.value=p?answer:0;j.marker=0;
   will_dsync_result_t out={0};seqs[p][i]=j.seq;
   will_status_t rc=exchange(&j,&out,&dur[p][i]);end[p][i]=esp_timer_get_time();
   if(rc || (p?out.status!=WILL_DSYNC_RELEASED:j.obj&1?out.status!=WILL_DSYNC_GRANTED:out.status!=WILL_DSYNC_SIGNALLED)){
    if(j.urgent)vTaskPrioritySet(NULL,original);
    atomic_store(&working,false);printf("ST FAIL BENCH %u %u %d %s\n",i,p,rc,status_name(out.status));vTaskDelete(NULL);return;
   }
   answer=out.value;
  }
  ++done;vTaskDelay(pdMS_TO_TICKS(4));
 }
 if(j.urgent)vTaskPrioritySet(NULL,original);
 for(unsigned i=0;i<done;++i)for(unsigned p=0;p<phases;++p)printf("X %u %u %u %"PRIu64" %"PRIu64"\n",j.tag,p,(unsigned)seqs[p][i],dur[p][i],end[p][i]);
 atomic_store(&working,false);printf("ST BENCH %u %u\n",j.tag,done);vTaskDelete(NULL);
}
static void start_job(void){
 if(atomic_exchange(&working,true)){puts("ST FAIL concurrent SERIAL worker");return;}
 if(xTaskCreate(worker,"dsync_application",12288,NULL,2,NULL)!=pdPASS){puts("ST FAIL worker");atomic_store(&working,false);}
}
/* Data publication fixture. The lock itself does not transfer WDSM ownership.
 * Only use completed API operations before release or after grant. */
static unsigned memop;
static uint32_t payload;
static will_status_t memrc;
static void mem_done(will_status_t s,void*x){(void)x;memrc=s;xSemaphoreGive(sem);}
static void page_done(will_status_t s,will_page_id_t p,void*x){(void)p;mem_done(s,x);}
static void memory_action(will_runtime_t*r,void*x){
 (void)x;will_wdsm_memory_t*m=will_runtime_memory(r);will_status_t s=WILL_ERR_INVALID;
 switch(memop){
 case 1:s=will_mem_alloc(m,4096,&ref,2500,page_done,NULL);break;
 case 2:s=will_mem_acquire(m,ref,2500,page_done,NULL);break;
 case 3:s=will_mem_write(m,ref,0,&payload,sizeof(payload));mem_done(s,NULL);return;
 case 4:s=will_mem_fetch(m,ref,0,&payload,sizeof(payload),2500,mem_done,NULL);break;
 case 5:s=will_mem_read(m,ref,0,&payload,sizeof(payload));mem_done(s,NULL);return;
 }
 if(s!=WILL_OK)mem_done(s,NULL);
}
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 if(!st_prepare()){puts("ST FAIL recorder");return;}sem=xSemaphoreCreateBinaryStatic(&sem_mem);
 char cmd[190],ms[13],ps[33],ls[33],extra;unsigned long long ep;
 puts("ST READY manual=1 flash=none");line(cmd,sizeof cmd);
 if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %u %c",&node,ms,ps,ls,&ep,&policy,&extra)!=6||node<1||node>2||!ep||policy>1||!hex(ms,peer,6)||!hex(ps,pmk,16)||!hex(ls,lmk,16)){puts("ST FAIL arming");return;}
 memset(cmd,0,sizeof cmd);memset(ps,0,sizeof ps);memset(ls,0,sizeof ls);epoch=ep;
 if(xTaskCreate(owner,"sync_owner",12288,NULL,5,NULL)!=pdPASS)return;
 for(;;){
  line(cmd,sizeof cmd);
  unsigned t,o,l,s,op,ms,u,n,pg,g,data;unsigned long long v,m,inc;
  if(!atomic_load(&runtime_ready)){puts("ST FAIL runtime not ready");continue;}
  if(sscanf(cmd,"GEN %llu %c",&inc,&extra)==1&&inc){incarnation=inc;puts("ST GEN");}
  else if(!strcmp(cmd,"DEFINE")&&node==1&&incarnation){if(will_runtime_post(rt,define_objects,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;}
  else if(sscanf(cmd,"CALL %u %u %u %u %u %llu %llu %u %u %c",&t,&o,&l,&s,&op,&v,&m,&ms,&u,&extra)==9&&o&&o<=4&&l<4&&u<=1&&ms<=10000&&ms&&incarnation){
   if(atomic_load(&working)){puts("ST FAIL busy app");continue;}
   job=(job_t){t,o,l,s,op,ms,u,0,v,m};printf("ST START %u\n",t);start_job();
  }else if(sscanf(cmd,"BENCH %u %u %u %u %u %u %c",&t,&o,&l,&s,&n,&u,&extra)==6&&o&&o<=4&&l<4&&u<=1&&n&&n<=64&&incarnation){
   if(atomic_load(&working)){puts("ST FAIL busy app");continue;}
   job=(job_t){.tag=t,.obj=o,.lane=l,.seq=s,.timeout=3000,.urgent=u,.num=n};start_job();
  }else if(sscanf(cmd,"OPT %u %u %c",&t,&u,&extra)==2&&u<=1&&!atomic_load(&working)){
   opt_tag=t;opt_mode=u;
   if(will_runtime_post(rt,opt_action,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;
  }else if(sscanf(cmd,"STAT %u %c",&t,&extra)==1){opt_tag=t;if(will_runtime_post(rt,measure_action,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;}
  else if(!strcmp(cmd,"PEER")){if(will_runtime_post(rt,peer_status_action,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;}
  else if(!strcmp(cmd,"DROP")){atomic_store(&drop_next,true);puts("ST DROP");}
  else if(!strcmp(cmd,"ARM")){if(will_runtime_post(rt,trace_action,(void*)1)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;puts("ST ARMED");}
  else if(!strcmp(cmd,"DUMP")){if(will_runtime_post(rt,trace_action,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(2000))!=pdTRUE)return;
   for(unsigned i=0;i<marks;++i)printf("R %u %u %u %u %u %"PRIu64"\n",trace[i].obj,trace[i].lane,(unsigned)trace[i].seq,trace[i].code,trace[i].phase,trace[i].time);
   printf("ST TRACE %u\n",marks);
  }else if(sscanf(cmd,"MEM %u %u %u %u %c",&op,&pg,&g,&data,&extra)==4 && !atomic_load(&working)){
   memop=op;payload=data;ref=(will_mem_ref_t){base+4096u*pg,g};
   if(will_runtime_post(rt,memory_action,NULL)!=WILL_OK||xSemaphoreTake(sem,pdMS_TO_TICKS(4000))!=pdTRUE){puts("ST FAIL mem timeout");return;}
   printf("ST MEM %d %lu %lu %lu\n",memrc,(unsigned long)((ref.address-base)/4096u),(unsigned long)ref.generation,(unsigned long)payload);
  }else puts("ST FAIL command");
 }
}
