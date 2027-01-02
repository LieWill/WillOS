/* Two-node full 4KiB page pipeline benchmark. Manual pairing in RAM. No test or Flash
 * storage on boot; no serial writes on either measured critical path. */
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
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
static will_mem_ref_t refs[4];
static void pump(void);
static const uintptr_t base=0x10000000;


static will_wcp_trace_t nettrace;
static void line(char*s,size_t n){size_t i=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}if(c=='\n'||c=='\r'){if(i){s[i]=0;return;}}else if(i+1<n)s[i++]=c;else{puts("ST FAIL line");abort();}}}
static bool hex(const char*s,uint8_t*out,unsigned n){if(strlen(s)!=2*n||strspn(s,"0123456789abcdefABCDEF")!=2*n)return false;for(unsigned i=0;i<n;i++){unsigned v;char b[3]={s[2*i],s[2*i+1],0};if(sscanf(b,"%2x",&v)!=1)return false;out[i]=v;}return true;}
static void tick(will_wcp_t*w,uint64_t now,void*ctx){(void)w;(void)ctx;WST(WST_TICK,0,0,0);will_runtime_update(rt,now);pump();bool a=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE && will_mem_peer_online(will_runtime_memory(rt));if(a!=atomic_exchange(&up,a))printf("ST STATE %u %u\n",node,a);}
static void owner(void*x){(void)x;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile)||radio.profile.control.phy!=WILL_NET_HT20_72M2||radio.profile.data.phy!=WILL_NET_HT20_72M2){puts("ST FAIL PHY");vTaskDelete(NULL);return;}
 will_wcp_config_t net={.local_id=node,.epoch=epoch,.secure=true,.frame_limit=1470,.peer_count=1};
 #ifdef WCP_NEXT_MULTIFRAG
 net.multi_fragment=true;
#endif
 /* The TAKEN terminal-ACK option stays off in all cohorts; it has a
  * separate previous A/B, and must not confound these transport changes. */
#ifdef WCP_NEXT_MUX
 net.control_mux=true;
#endif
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
/* Owner-only callbacks record outcomes; pump never reenters services from them.
 * Application waits independently of owner. A fixture terminal failure aborts
 * this test (not a cancellation or proof of an uncertain migration outcome). */
enum { MAX_PAGE=4, WORDS=1024 };
static uint32_t data[WORDS];
static uint64_t incarnation;
static unsigned alloc_index;
static will_status_t alloc_rc;
static will_page_id_t alloc_page;
static unsigned fill_ver, opt_tag, opt_mode, applied;
static bool action_ok;
static atomic_bool sig_pending, mutex_pending;
static unsigned seq, mutex_seq;
static StaticSemaphore_t sig_storage, mutex_storage;
static SemaphoreHandle_t sig_sem, mutex_sem;
typedef struct {
 unsigned index;
 unsigned attempts, busy;
 bool submitted, done;
 will_status_t rc;
 uint64_t start_us,end_us;
} item_t;
typedef struct {
 unsigned tag,width,version,mix,offset;
 uint64_t begin_us,all_us,verify_us,sig_us,lock_us,unlock_us;
 will_status_t sig_rc,lock_rc,unlock_rc;
 unsigned sig_state,lock_state,unlock_state, errors, complete;
 bool running;
 item_t pages[MAX_PAGE];
} batch_t;
static batch_t batch;
static uint32_t value(unsigned pg,unsigned i,unsigned v){
 uint32_t x=UINT32_C(0xb7e15162) ^ pg*UINT32_C(0x01030107) ^ i*UINT32_C(0x9e3779b9) ^ v*UINT32_C(0xdeadbeef);
 x ^= x>>16;x *= UINT32_C(0x85ebca6b);x ^= x>>13;x *= UINT32_C(0xc2b2ae35);x ^= x>>16;
 return x;
}
static unsigned pg(unsigned i){return (unsigned)((refs[i].address-base)/4096u);}
static void allocate_done(will_status_t rc,will_page_id_t p,void*x){
 (void)x;alloc_rc=rc;alloc_page=p;xSemaphoreGive(sem);
}
static void allocate(will_runtime_t*r,void*x){
 (void)x;
 will_status_t rc=will_mem_alloc(will_runtime_memory(r),4096,&refs[alloc_index],5000,allocate_done,NULL);
 if(rc!=WILL_OK)allocate_done(rc,0,NULL);
}
static void fill(will_runtime_t*r,void*x){
 (void)x;will_wdsm_memory_t*m=will_runtime_memory(r);action_ok=true;
 for(unsigned i=0;i<MAX_PAGE;++i){
  if(!refs[i].generation){action_ok=false;break;}
  for(unsigned j=0;j<WORDS;++j)data[j]=value(pg(i),j,fill_ver);
  if(will_mem_write(m,refs[i],0,data,sizeof data)!=WILL_OK){action_ok=false;break;}
 }
 xSemaphoreGive(sem);
}
static void define(will_runtime_t*r,void*x){
 (void)x;
 will_dsync_t*s=will_runtime_sync(r);
 action_ok=s && will_dsync_define(s,(will_dsync_ref_t){.home=node,.object=2,.generation=incarnation},false)
  && will_dsync_define(s,(will_dsync_ref_t){.home=node,.object=3,.generation=incarnation},true);
 if(action_ok)will_dsync_short_ack(s,true);
 xSemaphoreGive(sem);
}
static void opt(will_runtime_t*r,void*x){
 (void)x;applied=0;action_ok=true;
 will_wdsm_memory_t*m=will_runtime_memory(r);
 if(will_mem_peer_pipeline(m,(opt_mode&4u)!=0))applied|=(opt_mode&4u);
 else action_ok=false;
 will_wcp_t*w=will_runtime_transport(r);
#ifdef WCP_NEXT_MULTIFRAG
 if(will_wcp_peer_multifrag(w,3-node) && will_wcp_set_multi_fragment(w,(opt_mode&1u)!=0))
  applied|=(opt_mode&1u);
 else action_ok=false;
#else
 if(opt_mode&1u) action_ok=false;
#endif
#ifdef WCP_NEXT_MUX
 will_wcp_node_status_t peer_status={0};
 if(will_wcp_node_status(w,3-node,&peer_status) && peer_status.control_mux &&
    will_wcp_set_control_mux(w,(opt_mode&2u)!=0)) applied|=(opt_mode&2u);
 else action_ok=false;
#else
 if(opt_mode&2u) action_ok=false;
#endif
 (void)w;
 xSemaphoreGive(sem);
}
/* Snapshot state on owner, then print on the command/application task.
 * Neither printing nor inter-part pacing runs on the WCP owner. */
typedef struct {
 unsigned tag,sample,node,mode;
 will_wcp_stats_t st;
 will_wdsm_peer_stats_t ps;
 uint64_t migration_bytes;
 unsigned long rto1,rtobulk,acks,windows,busy,sdkbusy;
 unsigned imfree,immin,imlarge,psfree,psmin,pslarge;
} stat_snapshot_t;
static stat_snapshot_t snap;
static unsigned next_sample;
enum { STAT_PARTS=6 };
static void stats(will_runtime_t*r,void*x){
 (void)x;will_wdsm_memory_t*m=will_runtime_memory(r);
 will_wdsm_stats_t ms={0};will_wcp_espnow_diag_t d={0};
 memset(&snap,0,sizeof snap);
 snap.tag=opt_tag;snap.sample=++next_sample;snap.node=node;snap.mode=applied;
 action_ok=will_wdsm_peer_stats(m,&snap.ps);will_wdsm_stats(m,&ms);
 will_wcp_stats(will_runtime_transport(r),&snap.st);will_wcp_espnow_diag_sample(&d);
 snap.migration_bytes=ms.migration_bytes;
 snap.rto1=nettrace.retry_deadline_single;snap.rtobulk=nettrace.retry_deadline_multi;
 snap.acks=nettrace.feedback_ack_sent;snap.windows=nettrace.feedback_window_sent;
 snap.busy=d.window_busy;snap.sdkbusy=d.sdk_busy;
 snap.imfree=(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.immin=(unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.imlarge=(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.psfree=(unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 snap.psmin=(unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 snap.pslarge=(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 xSemaphoreGive(sem);
}
static void stat_group(unsigned part){
 const will_wcp_stats_t *st=&snap.st;
 const will_wdsm_peer_stats_t *ps=&snap.ps;
 switch(part){
 case 0:
  printf(" node=%u mode=%u tx=%"PRIu64" rx=%"PRIu64" txbytes=%"PRIu64
   " rxbytes=%"PRIu64" retries=%"PRIu64" rto1=%lu rtobulk=%lu fast=%"PRIu64,
   snap.node,snap.mode,st->tx_frames,st->rx_frames,st->tx_bytes,st->rx_bytes,st->retries,
   snap.rto1,snap.rtobulk,st->fast_retries);
  break;
 case 1:
  printf(" acks=%lu windows=%lu auth=%"PRIu64" drop=%"PRIu64" macfail=%"PRIu64
   " busy=%lu sdkbusy=%lu",snap.acks,snap.windows,st->auth_failed,st->rx_dropped,st->mac_failed,snap.busy,snap.sdkbusy);
  break;
 case 2:
  printf(" acquired=%"PRIu64" data_tx=%"PRIu64" published=%"PRIu64" taken=%"PRIu64
   " frozen_retries=%"PRIu64" frozen=%u waiting=%u queries=%lu migration_bytes=%"PRIu64,
   ps->acquired,ps->data_tx,ps->published,ps->taken,ps->frozen_retries,(unsigned)ps->frozen,
   (unsigned)ps->waiting,(unsigned long)ps->queries,snap.migration_bytes);
  break;
 case 3:
  printf(" acquire_sup=%"PRIu64" acquire_conf=%"PRIu64" taken_sup=%"PRIu64" taken_conf=%"PRIu64
   " fragt=%"PRIu64" rpeak=%u",st->p2p_implicit_ack_tx,st->p2p_implicit_ack_rx,
   st->p2p_taken_ack_tx,st->p2p_taken_ack_rx,st->fragment_retries,(unsigned)st->reassembly_peak);
  break;
 case 4:
  printf(" imfree=%u immin=%u imlarge=%u psfree=%u psmin=%u pslarge=%u",
   snap.imfree,snap.immin,snap.imlarge,snap.psfree,snap.psmin,snap.pslarge);
  break;
 case 5:
#ifdef WCP_NEXT_MULTIFRAG
  printf(" switches=%"PRIu64" peerpeak=%u",st->multifrag_interleaves,(unsigned)st->multifrag_peer_peak);
#endif
#ifdef WCP_NEXT_MUX
  printf(" muxctl=%"PRIu64" muxtail=%"PRIu64" muxrx=%"PRIu64" muxitx=%"PRIu64" muxirx=%"PRIu64,
   st->mux_control_tx,st->mux_tail_tx,st->mux_rx,st->mux_items_tx,st->mux_items_rx);
#endif
  break;
 default:break;
 }
}
static void emit_stats(bool multipart){
 if(!multipart)printf("ST STAT %u",snap.tag);
 for(unsigned i=0;i<STAT_PARTS;++i){
  if(multipart)printf("ST STATP %u sample=%u part=%u total=%u",snap.tag,snap.sample,i,(unsigned)STAT_PARTS);
  stat_group(i);
  /* The final token is mandatory; a torn UART/USB fragment cannot pass
   * host framing simply because it contained all expected field labels. */
  if(multipart){
   printf(" end=%u\n",snap.sample);
   if(i+1<STAT_PARTS)vTaskDelay(pdMS_TO_TICKS(2));
  }
 }
 if(!multipart)puts("");
}
static void page_done(will_status_t rc,will_page_id_t p,void*x){
 item_t*i=x;i->rc=rc;i->end_us=esp_timer_get_time();i->done=true;
 if(rc!=WILL_OK || pg(i->index)!=p)++batch.errors;
 ++batch.complete;
}
static void pump(void){
 if(!batch.running)return;
 will_wdsm_memory_t*m=will_runtime_memory(rt);
 for(unsigned i=0;i<batch.width;++i){
  item_t*it=&batch.pages[i];
  if(it->submitted || it->done)continue;
  if(esp_timer_get_time()-batch.begin_us>5000000){
   ++batch.errors;it->done=true;it->rc=WILL_ERR_BUSY;it->end_us=esp_timer_get_time();++batch.complete;continue;
  }
  it->start_us=esp_timer_get_time();++it->attempts;it->submitted=true;
  will_status_t rc=will_mem_acquire(m,refs[it->index],5000,page_done,it);
  if(rc==WILL_ERR_BUSY){it->submitted=false;++it->busy;break;}
  if(rc!=WILL_OK){++batch.errors;it->rc=rc;it->done=true;it->end_us=esp_timer_get_time();++batch.complete;}
 }
 if(batch.complete!=batch.width)return;
 batch.all_us=esp_timer_get_time()-batch.begin_us;
 if(!batch.errors){
  for(unsigned i=0;i<batch.width;++i){
   unsigned k=batch.offset+i;
   if(will_mem_read(m,refs[k],0,data,sizeof data)!=WILL_OK){++batch.errors;continue;}
   for(unsigned j=0;j<WORDS;++j)if(data[j]!=value(pg(k),j,batch.version))++batch.errors;
   if(batch.errors)break;
   for(unsigned j=0;j<WORDS;++j)data[j]=value(pg(k),j,batch.version+1);
   if(will_mem_write(m,refs[k],0,data,sizeof data)!=WILL_OK){++batch.errors;break;}
  }
 }
 batch.verify_us=esp_timer_get_time()-batch.begin_us-batch.all_us;
 batch.running=false;xSemaphoreGive(sem);
}
static void begin(will_runtime_t*r,void*x){
 (void)r;(void)x;batch.begin_us=esp_timer_get_time();batch.running=true;pump();
 if(batch.mix)xSemaphoreGive(sig_sem);
 if(batch.mix==2)xSemaphoreGive(mutex_sem);
}
static void signal_worker(void*x){
 (void)x;
 for(;;){
  if(xSemaphoreTake(sig_sem,portMAX_DELAY)!=pdTRUE)continue;
  will_dsync_request_t q={.ref={.home=3-node,.object=2,.generation=incarnation},.lane=0,.seq=++seq,.op=WILL_DSYNC_SIGNAL};
  will_dsync_result_t out={0};
  uint64_t start=esp_timer_get_time();
  batch.sig_rc=will_sync_call(rt,&q,5000,&out);batch.sig_us=esp_timer_get_time()-start;batch.sig_state=out.status;
  atomic_store(&sig_pending,false);
 }
}
/* Separate application worker/lane/object: SIGNAL, LOCK and UNLOCK may
 * coexist with reliable fragment transfers without application sleeps. */
static void mutex_worker(void*x){
 (void)x;
 for(;;){
  if(xSemaphoreTake(mutex_sem,portMAX_DELAY)!=pdTRUE)continue;
  const will_dsync_ref_t ref={.home=3-node,.object=3,.generation=incarnation};
  will_dsync_result_t out={0};
  uint64_t start=esp_timer_get_time();
  batch.lock_rc=will_sync_lock(rt,ref,0,++mutex_seq,5000,&out);
  batch.lock_us=esp_timer_get_time()-start;batch.lock_state=out.status;
  if(batch.lock_rc==WILL_OK&&out.status==WILL_DSYNC_GRANTED&&out.value){
   uint64_t token=out.value;
   memset(&out,0,sizeof out);start=esp_timer_get_time();
   batch.unlock_rc=will_sync_unlock(rt,ref,0,++mutex_seq,token,0,5000,&out);
   batch.unlock_us=esp_timer_get_time()-start;batch.unlock_state=out.status;
  }
  atomic_store(&mutex_pending,false);
 }
}
static bool post(void(*fn)(will_runtime_t*,void*),TickType_t deadline){
 return will_runtime_post(rt,fn,NULL)==WILL_OK && xSemaphoreTake(sem,deadline)==pdTRUE;
}
static void stop(void){for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void emit_batch(void){
   for(unsigned i=0;i<batch.width;++i){
    item_t*it=&batch.pages[i];
    printf("ST PAGE %u idx=%u page=%u rc=%d attempts=%u busy=%u start_us=%"PRIu64" end_us=%"PRIu64" elapsed_us=%"PRIu64"\n",
     batch.tag,i,pg(it->index),it->rc,it->attempts,it->busy,it->start_us-batch.begin_us,it->end_us-batch.begin_us,it->end_us-it->start_us);
    vTaskDelay(pdMS_TO_TICKS(2));
   }
   printf("ST BATCH %u node=%u width=%u ver=%u acquired_us=%"PRIu64" verify_us=%"PRIu64
    " signal_us=%"PRIu64" lock_us=%"PRIu64" unlock_us=%"PRIu64" offset=%u errors=%u\n",batch.tag,node,batch.width,batch.version,batch.all_us,batch.verify_us,batch.sig_us,batch.lock_us,batch.unlock_us,batch.offset,batch.errors);
}
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 if(!st_prepare()){puts("ST FAIL recorder");stop();}
 sem=xSemaphoreCreateBinaryStatic(&sem_mem);sig_sem=xSemaphoreCreateBinaryStatic(&sig_storage);
 mutex_sem=xSemaphoreCreateBinaryStatic(&mutex_storage);
 char cmd[190],ms[13],ps[33],ls[33],extra;unsigned long long ep;
 puts("ST READY manual=1 flash=none");line(cmd,sizeof cmd);
 if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %u %c",&node,ms,ps,ls,&ep,&policy,&extra)!=6||node<1||node>2||!ep||policy>1||!hex(ms,peer,6)||!hex(ps,pmk,16)||!hex(ls,lmk,16)){puts("ST FAIL arming");stop();}
 memset(cmd,0,sizeof cmd);memset(ps,0,sizeof ps);memset(ls,0,sizeof ls);epoch=ep;
 if(xTaskCreate(owner,"page_owner",12288,NULL,5,NULL)!=pdPASS || xTaskCreate(signal_worker,"page_signal",8192,NULL,6,NULL)!=pdPASS
  || xTaskCreate(mutex_worker,"page_mutex",8192,NULL,6,NULL)!=pdPASS){puts("ST FAIL task");stop();}
 for(;;){
  line(cmd,sizeof cmd);unsigned t,i,p,g,v,w,m,o;unsigned long long inc;
  if(!atomic_load(&runtime_ready)){puts("ST FAIL runtime not ready");stop();}
  if(sscanf(cmd,"GEN %llu %c",&inc,&extra)==1&&inc){incarnation=inc;puts("ST GEN");}
  else if(!strcmp(cmd,"DEFINE")&&incarnation){
   if(!post(define,pdMS_TO_TICKS(2000))||!action_ok){puts("ST FAIL define");stop();}puts("ST DEFINE");
  }else if(sscanf(cmd,"ALLOC %u %c",&i,&extra)==1&&node==1&&i<MAX_PAGE&&!refs[i].generation){
   alloc_index=i;if(!post(allocate,pdMS_TO_TICKS(6000))||alloc_rc!=WILL_OK){puts("ST FAIL alloc");stop();}
   printf("ST ALLOC %u %u %lu\n",i,(unsigned)alloc_page,(unsigned long)refs[i].generation);
  }else if(sscanf(cmd,"REF %u %u %u %c",&i,&p,&g,&extra)==3&&i<MAX_PAGE&&p<256&&g&&node==2){
   refs[i]=(will_mem_ref_t){base+4096u*p,g};printf("ST REF %u\n",i);
  }else if(sscanf(cmd,"FILL %u %u %c",&t,&v,&extra)==2&&node==1){
   fill_ver=v;if(!post(fill,pdMS_TO_TICKS(2000))||!action_ok){puts("ST FAIL fill");stop();}printf("ST FILL %u\n",t);
  }else if(sscanf(cmd,"OPT %u %u %c",&t,&m,&extra)==2&&m<8){
   opt_tag=t;opt_mode=m;
   if(!post(opt,pdMS_TO_TICKS(2000))){puts("ST FAIL opt");stop();}
   printf("ST OPT %u %u %u\n",t,applied,(unsigned)action_ok);
  }else if(sscanf(cmd,"STATP %u %c",&t,&extra)==1){
   opt_tag=t;if(!post(stats,pdMS_TO_TICKS(2000))||!action_ok){puts("ST FAIL stat");stop();}
   emit_stats(true);
  }else if(sscanf(cmd,"STAT %u %c",&t,&extra)==1){
   opt_tag=t;if(!post(stats,pdMS_TO_TICKS(2000))||!action_ok){puts("ST FAIL stat");stop();}
   emit_stats(false);
  }else if(!strcmp(cmd,"ARM")){
   st_arm();puts("ST ARMED");
  }else if(!strcmp(cmd,"DUMP")){
   st_dump();
  }else if(sscanf(cmd,"BENCH %u %u %u %u %u %c",&t,&w,&v,&m,&o,&extra)==5&&(w==1||w==2||w==4)&&o<MAX_PAGE&&w<=MAX_PAGE-o&&m<=2){
   for(i=0;i<w;++i)if(!refs[o+i].generation){puts("ST FAIL missing ref");stop();}
   batch=(batch_t){.tag=t,.width=w,.version=v,.mix=m,.offset=o};
   for(i=0;i<w;++i)batch.pages[i].index=o+i;
   atomic_store(&sig_pending,m!=0);atomic_store(&mutex_pending,m==2);
   if(!post(begin,pdMS_TO_TICKS(11000))){puts("ST FAIL bench timeout");stop();}
   uint64_t deadline=esp_timer_get_time()+6000000;
   while((atomic_load(&sig_pending)||atomic_load(&mutex_pending))&&esp_timer_get_time()<deadline)vTaskDelay(pdMS_TO_TICKS(1));
   if(atomic_load(&sig_pending)||(m&&(batch.sig_rc!=WILL_OK||batch.sig_state!=WILL_DSYNC_SIGNALLED))){puts("ST FAIL signal");stop();}
   if(atomic_load(&mutex_pending)||(m==2&&(batch.lock_rc!=WILL_OK||batch.lock_state!=WILL_DSYNC_GRANTED||
    batch.unlock_rc!=WILL_OK||batch.unlock_state!=WILL_DSYNC_RELEASED))){puts("ST FAIL mutex");stop();}
   emit_batch();
   if(batch.errors){puts("ST FAIL payload");stop();}
  }else if(sscanf(cmd,"LAST %u %c",&t,&extra)==1&&t==batch.tag&&!batch.running&&batch.complete==batch.width&&batch.width){
   /* Replay completed RAM statistics only, never issue another acquire. */
   emit_batch();
  }else{puts("ST FAIL command");stop();}
 }
}
