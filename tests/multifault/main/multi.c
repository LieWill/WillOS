/* Opt-in RAM-only, manually armed two-board C61 controlled fault test.
 * No app storage, code-cache writes, persistent pairing or flash API calls. */
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/runtime/sync.h"
#include "willos/flow_trace.h"
#include "willos/mm/pair_guard.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "hal/mmu_ll.h"
#include "riscv/csr.h"
#include "soc/soc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#if defined(CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE) || defined(CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION) || defined(CONFIG_ESP_WIFI_NVS_ENABLED)
#error "RAM-only fixture forbids persistent WiFi/PHY configuration"
#endif

enum { NALLOC=4, WORDS=1024, WORKERS=2, STACK=6144, RUNTIME_STACK=12288 };
enum { MODE_SEQ=0, MODE_PAR=1, MODE_PARK=2, MODE_SHARED=3, MODE_DENY=4, MODE_SINGLE=5 };
static will_runtime_t *rt;
static uintptr_t va;
static unsigned id;
static uint64_t epoch;
static uint8_t pmk[16],lmk[16],peer_mac[6];
static atomic_bool online;
static StaticSemaphore_t main_buffer;
static SemaphoreHandle_t main_wake;
static will_mem_ref_t refs[NALLOC],provisional;
static will_status_t alloc_status;
static unsigned alloc_page, nalloc;
static bool allocated_once;
static unsigned last_seq;
static uint64_t incarnation;
static StaticSemaphore_t sig_buf,mutex_buf,sig_done_buf,mutex_done_buf;
static SemaphoreHandle_t sig_sem,mutex_sem,sig_done,mutex_done;
static unsigned sig_seq,mutex_seq,case_mix;
typedef struct{will_status_t sig_rc,lock_rc,unlock_rc;unsigned sig_state,lock_state,unlock_state;uint64_t sig_us,lock_us,unlock_us;} mix_t;
static mix_t mixed;
static unsigned profile_tag,profile_multi,profile_policy,profile_fifo,profile_bundle,profile_early,profile_fast,profile_floor;
static atomic_bool profile_pending;
static bool profile_ok,profile_peer_multifrag,profile_peer_bundle;
static int64_t profile_deadline;
static void profile_poll(void);
static will_wcp_trace_t net_trace;
static int64_t us(void){return esp_timer_get_time();}
static will_wdsm_memory_t *memory(void){return will_runtime_memory(rt);}
enum {RC_ALLOC=1,RC_SET,RC_CASE,RC_PROFILE,RC_STAT,RC_STALE,RC_LINES=6,RC_BYTES=512};
typedef struct{unsigned kind,tag,n;char row[RC_LINES][RC_BYTES];} reply_cache_t;
/* Caller-only cache; never referenced from a scheduler/ISR or measured scope.
 * Keep PSRAM overhead out of internal WiFi/worker budget. Only an exact
 * tagged read-only LAST may replay a fully completed prior response. */
static reply_cache_t *business_cache,*stat_cache;
static void stop(void);
static void fail(const char*);
static void cache_begin(reply_cache_t*c,unsigned kind,unsigned tag){c->kind=kind;c->tag=tag;c->n=0;}
static void reply_line(reply_cache_t*c,const char *format,...){
 char row[RC_BYTES];va_list ap;va_start(ap,format);
 int n=vsnprintf(row,sizeof row,format,ap);va_end(ap);
 if(n<0||n>=(int)sizeof row||!n||row[n-1]!='\n')fail("reply format overflow");
 row[n-1]=0;
 if(c){if(c->n>=RC_LINES)fail("reply row limit");memcpy(c->row[c->n++],row,(size_t)n);}
 puts(row);vTaskDelay(1);
}
static void cache_replay(reply_cache_t*c,unsigned kind,unsigned tag){
 if(!c||c->kind!=kind||c->tag!=tag||!c->n)fail("LAST identity");
 printf("FULL MFLAST_BEGIN kind=%u sid=%u count=%u\n",kind,tag,c->n);
 for(unsigned i=0;i<c->n;i++){puts(c->row[i]);vTaskDelay(1);}
 printf("FULL MFLAST_END kind=%u sid=%u count=%u\n",kind,tag,c->n);
}
static void stop(void){fflush(stdout);for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void fail(const char *why){printf("FULL FAIL MF %s\n",why);stop();}
static void line(char *s,size_t n){size_t k=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}
 if(c=='\r'||c=='\n'){if(k){s[k]=0;return;}continue;}
 if(k+1>=n)fail("oversized command");
 s[k++]=(char)c;}}
static bool dehex(const char *s,uint8_t *out,unsigned n){if(strlen(s)!=2*n)return false;
 for(unsigned i=0;i<n;i++){unsigned v;char a[3]={s[2*i],s[2*i+1],0};if(strspn(a,"0123456789ABCDEFabcdef")!=2||sscanf(a,"%2x",&v)!=1)return false;out[i]=(uint8_t)v;}return true;}
static void tick(will_wcp_t *net,uint64_t now,void *ctx){(void)net;(void)ctx;will_runtime_update(rt,now);profile_poll();
 bool live=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE&&will_mem_peer_online(memory());
 bool prior=atomic_exchange(&online,live);
 if(prior!=live){printf("FULL %s node=%u\n",live?"ONLINE":"OFFLINE",id);fflush(stdout);}}
static void owner(void *arg){(void)arg;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile)||
   radio.profile.control.phy!=WILL_NET_HT20_72M2||radio.profile.data.phy!=WILL_NET_HT20_72M2)fail("PHY not fixed HT20 72.2");
 will_wcp_config_t net={.local_id=id,.secure=true,.epoch=epoch,.frame_limit=1470,.peer_count=1};
 net.multi_fragment=true;net.control_bundle=true;
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 net.peers[0].id=3-id;net.peers[0].encrypted=true;memcpy(net.peers[0].mac,peer_mac,6);memcpy(net.peers[0].lmk,lmk,16);radio.peers[0]=net.peers[0];
 net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t config={.network=net,.master=1,.roster=3,.base=va,.page_size=4096,.job_priority=3,.peer_pages=true,.transparent_peer_pages=true,.enable_sync=true};
 rt=will_runtime_open(&config);if(!rt)fail("runtime open");
 will_dsync_t *sync=will_runtime_sync(rt);
 if(!sync||!will_dsync_define(sync,(will_dsync_ref_t){.home=id,.object=2,.generation=incarnation},false)||
    !will_dsync_define(sync,(will_dsync_ref_t){.home=id,.object=3,.generation=incarnation},true))fail("sync object define");
 will_dsync_short_ack(sync,true);
 if(!will_wcp_trace_attach(will_runtime_transport(rt),&net_trace))fail("net trace counters");
 printf("FULL BOUND node=%u va=%08lx secure=1 frame=1470 phy=HT20_72.2\n",id,(unsigned long)va);
 while(will_wcp_espnow_until(will_runtime_transport(rt),tick,NULL,will_runtime_prepare_wait(rt))){}
 fail("transport stopped");}
static void profile_poll(void){
 if(!atomic_load(&profile_pending))return;
 will_wcp_t *w=will_runtime_transport(rt);will_wdsm_peer_stats_t ps={0};
 will_wcp_node_status_t peer={0};will_wcp_stats_t qs={0};will_wcp_stats(w,&qs);
 bool ready=will_wdsm_peer_stats(memory(),&ps)&&!ps.waiting&&!ps.frozen&&!qs.reassembly_used&&!qs.queue_depth[0]&&!qs.queue_depth[1]&&!qs.queue_depth[2]&&
      will_wcp_node_status(w,3-id,&peer)&&peer.online&&peer.control_bundle&&will_wcp_peer_multifrag(w,3-id);
 bool applied=false;
 if(ready)applied=will_wcp_set_multifrag_policy(w,(will_wcp_multifrag_policy_t)profile_policy)&&
      will_wcp_set_multi_fragment(w,profile_multi!=0)&&
      will_wcp_set_control_bundle(w,profile_bundle!=0)&&
      will_mem_peer_fault_fifo(memory(),profile_fifo!=0)&&
      will_mem_peer_fault_early_wake(memory(),profile_early!=0)&&
      will_wcp_set_single_fast(w,profile_fast!=0)&&
      will_wcp_set_bulk_rto_floor(w,(uint16_t)profile_floor);
 if(!applied&&us()<profile_deadline)return;
 profile_ok=applied;profile_peer_multifrag=will_wcp_peer_multifrag(w,3-id);profile_peer_bundle=peer.control_bundle;
 atomic_store(&profile_pending,false);
 xSemaphoreGive(main_wake);}
static void profile_request(will_runtime_t*r,void*ctx){
 (void)r;(void)ctx;atomic_store(&profile_pending,true);profile_poll();}
static void profile_command(const char *cmd){
 char extra;
 if(sscanf(cmd,"PROFILE %u %u %u %u %u %u %u %u %c",&profile_tag,&profile_multi,&profile_policy,&profile_fifo,&profile_bundle,&profile_early,&profile_fast,&profile_floor,&extra)!=8||
    !profile_tag||profile_multi>1||profile_policy>3||profile_fifo>1||profile_bundle>1||profile_early>1||profile_fast>1||(profile_floor!=0&&profile_floor!=40&&profile_floor!=60))fail("profile args");
 profile_ok=false;profile_deadline=us()+3000000;
 if(will_runtime_post(rt,profile_request,NULL)!=WILL_OK||xSemaphoreTake(main_wake,pdMS_TO_TICKS(5000))!=pdTRUE||!profile_ok)fail("profile quiescence/negotiation");
 cache_begin(business_cache,RC_PROFILE,profile_tag);
 reply_line(business_cache,"FULL MFPROFILE sid=%u node=%u multi=%u policy=%u fifo=%u bundle=%u early=%u fast=%u floor=%u peer_multifrag=%u peer_bundle=%u\n",profile_tag,id,profile_multi,profile_policy,profile_fifo,profile_bundle,profile_early,profile_fast,profile_floor,(unsigned)profile_peer_multifrag,(unsigned)profile_peer_bundle);}
static uint32_t pattern(unsigned pg,unsigned word,unsigned ver){return UINT32_C(0x12345678)^(pg*UINT32_C(0x01030107))^(word*UINT32_C(0x9e3779b9))^(ver*UINT32_C(0xdeadbeef));}
static unsigned index_of(will_mem_ref_t ref){return(unsigned)((ref.address-va)/4096u);}
static bool parse_ref(unsigned page,unsigned generation,will_mem_ref_t *ref){
 if(page>=256||!generation)return false;
 *ref=(will_mem_ref_t){.address=va+4096u*page,.generation=generation};
 return true;}
static void allocated(will_status_t status,will_page_id_t page,void *arg){(void)arg;alloc_status=status;alloc_page=page;xSemaphoreGive(main_wake);}
static void alloc_cb(will_runtime_t *r,void *arg){(void)arg;will_status_t rc=will_mem_alloc(will_runtime_memory(r),4096,&provisional,10000,allocated,NULL);if(rc!=WILL_OK)allocated(rc,0,NULL);}
static void allocate(void){
 if(id!=1||allocated_once)fail("allocation phase");
 allocated_once=true;cache_begin(business_cache,RC_ALLOC,1);
 for(unsigned i=0;i<NALLOC;i++){provisional=(will_mem_ref_t){0};
  if(will_runtime_post(rt,alloc_cb,NULL)!=WILL_OK||xSemaphoreTake(main_wake,pdMS_TO_TICKS(12000))!=pdTRUE||
     alloc_status!=WILL_OK||!provisional.generation||provisional.address!=va+alloc_page*4096u)fail("page allocate");
  for(unsigned k=0;k<nalloc;k++)if(refs[k].address==provisional.address)fail("duplicate allocation");
  refs[nalloc++]=provisional;reply_line(business_cache,"FULL MFALLOC page=%u gen=%lu\n",alloc_page,(unsigned long)provisional.generation);
 }
 reply_line(business_cache,"FULL MFALLOC_DONE n=%u\n",nalloc);
}
typedef struct{
 will_wdsm_peer_stats_t ps;will_wcp_stats_t ws;
 will_wcp_espnow_diag_t diag;
 unsigned int_free,int_low,int_large,psram_free,psram_low,psram_large,backoff;
} stat_t;
static stat_t snap;
static void stats_cb(will_runtime_t *r,void *ctx){(void)ctx;unsigned first[3],count[3];bool deny=false;
 memset(&snap,0,sizeof snap);
 if(!will_wdsm_peer_stats(will_runtime_memory(r),&snap.ps)||!will_pair_guard_range_sample(first,count,&deny)||!deny||count[0]||count[1]||count[2])fail("idle permission state");
 will_wcp_t *w=will_runtime_transport(r);will_wcp_stats(w,&snap.ws);will_wcp_espnow_diag_sample(&snap.diag);
 snap.backoff=will_wcp_multifrag_backoff(w,3-id);
 snap.int_free=heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.int_low=heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.int_large=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
 snap.psram_free=heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 snap.psram_low=heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 snap.psram_large=heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 xSemaphoreGive(main_wake);}
static void stat_command(unsigned sid){
 if(will_runtime_post(rt,stats_cb,NULL)!=WILL_OK||xSemaphoreTake(main_wake,pdMS_TO_TICKS(3000))!=pdTRUE)fail("statistics callback");
 will_wcp_stats_t *w=&snap.ws;will_wdsm_peer_stats_t *a=&snap.ps;
 reply_cache_t *cache=sid?stat_cache:NULL;if(cache)cache_begin(cache,RC_STAT,sid);
 static will_ft_cpu_snapshot_t cpu;bool valid=will_ft_cpu_sample(&cpu)&&cpu.complete;
 uint64_t owner_cpu=0,wifi_cpu=0;unsigned owner_n=0,wifi_n=0;
 if(valid){for(unsigned i=0;i<cpu.count;i++){if(!strcmp(cpu.tasks[i].name,"mf_owner")){owner_cpu+=cpu.tasks[i].runtime_us;owner_n++;}
  if(!strcmp(cpu.tasks[i].name,"wifi")){wifi_cpu+=cpu.tasks[i].runtime_us;wifi_n++;}}}
 reply_line(cache,"FULL MFCPU sid=%u node=%u valid=%u total=%llu idle=%llu other=%llu count=%lu owner_us=%llu wifi_us=%llu owner_n=%u wifi_n=%u\n",sid,id,(unsigned)valid,
 (unsigned long long)(valid?cpu.total_us:0),(unsigned long long)(valid?cpu.idle_us:0),(unsigned long long)(valid?cpu.other_us:0),(unsigned long)(valid?cpu.count:0),(unsigned long long)owner_cpu,(unsigned long long)wifi_cpu,owner_n,wifi_n);
 reply_line(cache,"FULL MFSTAT sid=%u node=%u rto1=%lu rtobulk=%lu busy=%lu sdkbusy=%lu interleave=%llu overlap=%llu peak=%u reassembly_used=%lu reassembly_peak=%lu pressure=%llu backoff=%u bundle_tx=%llu bundle_tail=%llu bundle_rx=%llu bundle_items_tx=%llu bundle_items_rx=%llu fifo_turns=%lu fifo_reordered=%lu fifo_deferred=%lu\n",
 sid,id,(unsigned long)net_trace.retry_deadline_single,(unsigned long)net_trace.retry_deadline_multi,(unsigned long)snap.diag.window_busy,(unsigned long)snap.diag.sdk_busy,
 (unsigned long long)w->multifrag_interleaves,(unsigned long long)w->multifrag_overlap_starts,(unsigned)w->multifrag_peer_peak,(unsigned long)w->reassembly_used,(unsigned long)w->reassembly_peak,
 (unsigned long long)w->multifrag_pressure_events,snap.backoff,
 (unsigned long long)w->bundle_tx,(unsigned long long)w->bundle_tail_tx,(unsigned long long)w->bundle_rx,(unsigned long long)w->bundle_items_tx,(unsigned long long)w->bundle_items_rx,
 (unsigned long)a->fifo_wait_turns,(unsigned long)a->fifo_wait_reordered,(unsigned long)a->fifo_wait_deferred);
 reply_line(cache,"FULL MFADV sid=%u node=%u bidi_defers=%llu fast_admit=%llu fast_skip=%llu tail_trials=%llu tail_no_room=%llu tail_no_candidate=%llu tail_guarded=%llu tail_packed=%llu\n",sid,id,
 (unsigned long long)w->multifrag_bidi_defers,(unsigned long long)w->single_fast_admit,(unsigned long long)w->single_fast_bundle_skip,
 (unsigned long long)w->tail_trials,(unsigned long long)w->tail_no_room,(unsigned long long)w->tail_no_candidate,(unsigned long long)w->tail_guarded,(unsigned long long)w->tail_packed);
 reply_line(cache,"FULL NET sid=%u node=%u acquired=%llu published=%llu taken=%llu data_tx=%llu frozen=%u waiting=%u tx=%llu rx=%llu retries=%llu auth_fail=%llu drops=%llu int_free=%u int_low=%u int_large=%u psram_free=%u psram_low=%u psram_large=%u\n",
 sid,id,(unsigned long long)a->acquired,(unsigned long long)a->published,(unsigned long long)a->taken,(unsigned long long)a->data_tx,(unsigned)a->frozen,(unsigned)a->waiting,
 (unsigned long long)w->tx_frames,(unsigned long long)w->rx_frames,(unsigned long long)w->retries,(unsigned long long)w->auth_failed,(unsigned long long)w->rx_dropped,
 snap.int_free,snap.int_low,snap.int_large,snap.psram_free,snap.psram_low,snap.psram_large);}
typedef struct {unsigned version,words,errors;} init_t;
static void initialize_body(const will_mem_ref_t *rs,size_t n,void *ctx){init_t *x=ctx;
 for(size_t k=0;k<n;k++){volatile uint32_t *p=(volatile uint32_t *)(uintptr_t)rs[k].address;unsigned pg=index_of(rs[k]);
  for(unsigned i=0;i<WORDS;i++)p[i]=pattern(pg,i,x->version);
  for(unsigned i=0;i<WORDS;i++){if(p[i]!=pattern(pg,i,x->version))x->errors++;x->words++;}}}
static void initialize(const char *cmd){unsigned version,p[2],g[2],count=2;char extra;
 int fields;
 if(!strncmp(cmd,"SET1 ",5)){count=1;fields=sscanf(cmd,"SET1 %u %u:%u %c",&version,&p[0],&g[0],&extra);
  if(fields!=3||!version)fail("initialize singleton args");}
 else{fields=sscanf(cmd,"SET %u %u:%u %u:%u %c",&version,&p[0],&g[0],&p[1],&g[1],&extra);
  if(fields!=5||!version||p[0]==p[1])fail("initialize args");}
 will_mem_ref_t rs[2];for(unsigned i=0;i<count;i++)if(!parse_ref(p[i],g[i],&rs[i]))fail("initialize ref");
 init_t x={.version=version};int64_t start=us();will_status_t status=will_vmem_run_refs(memory(),rs,count,10000,initialize_body,&x);
 cache_begin(business_cache,RC_SET,version);
 reply_line(business_cache,"FULL MFSET node=%u status=%d ver=%u words=%u errors=%u us=%lld\n",id,status,version,x.words,x.errors,(long long)(us()-start));
 if(status!=WILL_OK||x.words!=count*WORDS||x.errors)fail("initialize data");}

typedef struct{
 will_mem_ref_t ref,foreign;
 unsigned escaped;
 uint64_t run_accounted_us;
 unsigned idx,page,ver,mode,words,errors,checks,allowed,after_words,stack_low;
 will_status_t rc;
 int64_t began,first_us,first_at,ended;
 will_vmem_fault_timing_t timing; bool timing_valid;
 StaticSemaphore_t ready_s,go_s,park_s,resume_s,done_s;
 SemaphoreHandle_t ready,go,park,resume,done;
} work_t;
static work_t work[WORKERS];
/* Exact hardware exception site: last_pc must be this lw rather than a
 * synthetic signal. Labels are data for comparison, never executed directly. */
extern char mf_load_pc[];
static uint32_t __attribute__((noinline,noclone)) fixed_load(const volatile uint32_t *ptr){uint32_t val;
 asm volatile(".global mf_load_pc\n mf_load_pc: lw %0,0(%1)":"=r"(val):"r"(ptr):"memory");return val;}
static bool scope_readback(unsigned page,bool expect_page){
 unsigned first[3],count[3];bool deny=false,own=false;
 if(!will_pair_guard_range_sample(first,count,&deny)||!deny)return false;
 for(unsigned i=0;i<3;i++)if(count[i]){
   if(!expect_page||first[i]!=page||count[i]!=1u)return false;
   own=true;
 }
 return expect_page==own;
}
static void gate(SemaphoreHandle_t s){if(xSemaphoreTake(s,pdMS_TO_TICKS(15000))!=pdTRUE)fail("worker gate timeout");}
static void bounded_worker_body(const will_mem_ref_t *r,size_t n,void *ctx){work_t *w=ctx;
 if(n!=1||r[0].address!=w->ref.address||r[0].generation!=w->ref.generation)fail("worker scope identity");
 xSemaphoreGive(w->ready);gate(w->go);w->began=us();
 volatile uint32_t *p=(volatile uint32_t *)(uintptr_t)r[0].address;
 uint32_t got=fixed_load(&p[0]);w->first_at=us();w->first_us=w->first_at-w->began;
 w->timing_valid=will_vmem_last_fault_timing(&w->timing);
 if(got!=pattern(w->page,0,w->ver))w->errors++;
 w->checks++;if(scope_readback(w->page,true))w->allowed++;
 for(unsigned i=0;i<WORDS;i++){if(p[i]!=pattern(w->page,i,w->ver))w->errors++;w->words++;}
 if(w->mode==MODE_PARK||w->mode==MODE_DENY){
   xSemaphoreGive(w->park);gate(w->resume);
   // Hardware should again expose only this worker's single page after switch.
   w->checks++;if(scope_readback(w->page,true))w->allowed++;
   if(w->mode==MODE_DENY&&w->idx==0){
      /* This is an intentional denied load of another controlled worker's
       * test object while that worker remains parked. The fault handler
       * must return REJECTED without exposing a value or resuming lw. */
      (void)fixed_load((const volatile uint32_t *)(uintptr_t)w->foreign.address);
      w->escaped++;
      return;
   }
 }
 if(w->mode!=MODE_SHARED){for(unsigned i=0;i<WORDS;i++)p[i]=pattern(w->page,i,w->ver+1);}
 unsigned v=w->mode==MODE_SHARED?w->ver:w->ver+1;
 for(unsigned i=0;i<WORDS;i++){if(p[i]!=pattern(w->page,i,v))w->errors++;w->after_words++;}
}
static void signal_worker(void *arg){(void)arg;for(;;){
 if(xSemaphoreTake(sig_sem,portMAX_DELAY)!=pdTRUE)continue;
 const will_dsync_ref_t ref={.home=3-id,.object=2,.generation=incarnation};
 will_dsync_result_t r={0};int64_t t=us();
 mixed.sig_rc=will_sync_signal(rt,ref,0,++sig_seq,5000,&r);mixed.sig_state=r.status;mixed.sig_us=us()-t;
 xSemaphoreGive(sig_done);
 }}
static void mutex_worker(void *arg){(void)arg;for(;;){
 if(xSemaphoreTake(mutex_sem,portMAX_DELAY)!=pdTRUE)continue;
 const will_dsync_ref_t ref={.home=3-id,.object=3,.generation=incarnation};
 will_dsync_result_t r={0};int64_t t=us();
 mixed.lock_rc=will_sync_lock(rt,ref,0,++mutex_seq,5000,&r);mixed.lock_state=r.status;mixed.lock_us=us()-t;
 if(mixed.lock_rc==WILL_OK&&r.status==WILL_DSYNC_GRANTED&&r.value){uint64_t token=r.value;
  memset(&r,0,sizeof r);t=us();mixed.unlock_rc=will_sync_unlock(rt,ref,0,++mutex_seq,token,0,5000,&r);mixed.unlock_state=r.status;mixed.unlock_us=us()-t;}
 xSemaphoreGive(mutex_done);
 }}
static void start_case_gates(SemaphoreHandle_t a,SemaphoreHandle_t b){
 vTaskSuspendAll();xSemaphoreGive(a);if(b)xSemaphoreGive(b);
 if(case_mix)xSemaphoreGive(sig_sem);
 if(case_mix==2)xSemaphoreGive(mutex_sem);
 (void)xTaskResumeAll();
}
static void worker(void *arg){work_t *w=arg;w->rc=will_vmem_run_refs(memory(),&w->ref,1,10000,bounded_worker_body,w);
 w->ended=us();w->stack_low=(unsigned)uxTaskGetStackHighWaterMark(NULL);
#if defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS) && defined(CONFIG_FREERTOS_USE_TRACE_FACILITY)
 TaskStatus_t info={0};vTaskGetInfo(NULL,&info,pdFALSE,eRunning);
 w->run_accounted_us=info.ulRunTimeCounter; /* cumulative scheduled intervals, excludes current final slice */
#endif
 xSemaphoreGive(w->done);vTaskDelete(NULL);}
static void prepare(unsigned i,will_mem_ref_t r,unsigned version,unsigned mode){
 work_t *w=&work[i];memset(w,0,sizeof(*w));w->ref=r;w->idx=i;w->page=index_of(r);w->ver=version;w->mode=mode;
 w->ready=xSemaphoreCreateBinaryStatic(&w->ready_s);w->go=xSemaphoreCreateBinaryStatic(&w->go_s);w->park=xSemaphoreCreateBinaryStatic(&w->park_s);
 w->resume=xSemaphoreCreateBinaryStatic(&w->resume_s);w->done=xSemaphoreCreateBinaryStatic(&w->done_s);
 if(!w->ready||!w->go||!w->park||!w->resume||!w->done)fail("worker semaphores");
}
static void launch(unsigned i){if(xTaskCreate(worker,"mf_worker",STACK,&work[i],6,NULL)!=pdPASS)fail("worker launch");}
static void release_pair(SemaphoreHandle_t a,SemaphoreHandle_t b){
 vTaskSuspendAll();xSemaphoreGive(a);xSemaphoreGive(b);(void)xTaskResumeAll();}
static void worker_delete_sems(work_t *w){vSemaphoreDelete(w->ready);vSemaphoreDelete(w->go);vSemaphoreDelete(w->park);vSemaphoreDelete(w->resume);vSemaphoreDelete(w->done);}
static void mfcase(const char *cmd){
 unsigned seq,mode,version,p[2],g[2];char extra;case_mix=0;
 int fields;
 if(!strncmp(cmd,"BCASE ",6)){
  fields=sscanf(cmd,"BCASE %u %u %u %u %u:%u %u:%u %c",&seq,&mode,&case_mix,&version,&p[0],&g[0],&p[1],&g[1],&extra);
  if(fields!=8||case_mix>2)fail("BCASE arguments");
 }else{
  fields=sscanf(cmd,"CASE %u %u %u %u:%u %u:%u %c",&seq,&mode,&version,&p[0],&g[0],&p[1],&g[1],&extra);
  if(fields!=7)fail("CASE arguments");
 }
 unsigned workers=mode==MODE_SINGLE?1u:2u;
 if(seq!=last_seq+1||mode>MODE_SINGLE||!version||
    ((mode==MODE_SHARED||mode==MODE_SINGLE)?(p[0]!=p[1]||g[0]!=g[1]):p[0]==p[1]))fail("case arguments");
 last_seq=seq;
#ifndef CONFIG_WILL_WDSM_MULTI_FAULT
 if(mode!=MODE_SEQ&&mode!=MODE_SINGLE)fail("parallel mode requires multi fault configuration");
#endif
 for(unsigned i=0;i<workers;i++){will_mem_ref_t r;if(!parse_ref(p[i],g[i],&r))fail("case reference");prepare(i,r,version,mode);}
 if(workers==2){work[0].foreign=work[1].ref;work[1].foreign=work[0].ref;}
 memset(&mixed,0,sizeof mixed);
 unsigned before_l,before_s,before_r,after_l,after_s,after_r;uintptr_t pc;
 will_pair_fault_sample(&before_l,&before_s,&before_r,&pc);
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
 will_vmem_multi_stats_t m0={0},m1={0};will_vmem_multi_stats(&m0);
#endif
 int64_t start=us(),release_us=0;bool parked_deny=true;
 if(mode==MODE_SEQ||mode==MODE_SINGLE){
   for(unsigned i=0;i<workers;i++){launch(i);gate(work[i].ready);if(!i){release_us=us();start_case_gates(work[i].go,NULL);}else xSemaphoreGive(work[i].go);gate(work[i].done);}
 }else{
   launch(0);launch(1);gate(work[0].ready);gate(work[1].ready);release_us=us();
   start_case_gates(work[0].go,work[1].go);
   if(mode==MODE_PARK||mode==MODE_DENY){gate(work[0].park);gate(work[1].park);
      parked_deny=scope_readback(0,false);
      if(mode==MODE_DENY){
         xSemaphoreGive(work[0].resume);gate(work[0].done);
         if(xSemaphoreTake(work[1].done,0)==pdTRUE)fail("healthy worker prematurely ended");
         if(!scope_readback(0,false))fail("denied scope left grants");
         xSemaphoreGive(work[1].resume);gate(work[1].done);
      }else{release_pair(work[0].resume,work[1].resume);gate(work[0].done);gate(work[1].done);}
   }else{gate(work[0].done);gate(work[1].done);}
 }
 const int64_t end=us();
 if(case_mix){gate(sig_done);if(case_mix==2)gate(mutex_done);}
 const int64_t joint_end=us();cache_begin(business_cache,RC_CASE,seq);
 will_pair_fault_sample(&after_l,&after_s,&after_r,&pc);
 bool idle_deny=scope_readback(0,false);
 int64_t last_first=work[0].first_at;
 if(workers==2&&work[1].first_at>last_first)last_first=work[1].first_at;
 for(unsigned i=0;i<workers;i++){work_t *w=&work[i];
  reply_line(business_cache,"FULL MFWORK seq=%u worker=%u page=%u status=%d words=%u after=%u errors=%u checks=%u grant_ok=%u escaped=%u began_us=%lld first_at_us=%lld end_us=%lld first_us=%lld run_accounted_us=%llu stack_low=%u timing_valid=%u ready_at=%lu notify_at=%lu sched_at=%lu pma_at=%lu resume_at=%lu\n",
    seq,i,w->page,w->rc,w->words,w->after_words,w->errors,w->checks,w->allowed,w->escaped,(long long)(w->began-start),(long long)(w->first_at-start),(long long)(w->ended-start),(long long)w->first_us,(unsigned long long)w->run_accounted_us,w->stack_low,(unsigned)w->timing_valid,(unsigned long)w->timing.ready_us,(unsigned long)w->timing.notify_us,(unsigned long)w->timing.scheduled_us,(unsigned long)w->timing.pma_us,(unsigned long)w->timing.resume_us);
  bool denied=(mode==MODE_DENY&&i==0);
  if((denied?w->rc!=WILL_ERR_REJECTED:w->rc!=WILL_OK)||w->words!=WORDS||w->after_words!=(denied?0:WORDS)||w->errors||w->escaped||w->allowed!=w->checks||!w->checks)fail("worker data or permissions");
 }
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
 will_vmem_multi_stats(&m1);
 reply_line(business_cache,"FULL MFMULTI seq=%u contexts_peak=%u faults=%u restores=%u acquisitions=%u coalesced=%u switches=%u grant_switches=%u denied=%u fifo_selected=%u fifo_reordered=%u fifo_notifications=%u fifo_batches=%u fifo_waiter_timeouts=%u early_batches=%u early_workers=%u\n",
  seq,m1.contexts_peak,m1.faults-m0.faults,m1.restores-m0.restores,m1.acquisitions-m0.acquisitions,
  m1.coalesced-m0.coalesced,m1.switches-m0.switches,m1.grant_switches-m0.grant_switches,m1.denied-m0.denied,
  m1.fifo_selected-m0.fifo_selected,m1.fifo_reordered-m0.fifo_reordered,m1.fifo_notifications-m0.fifo_notifications,m1.fifo_batches-m0.fifo_batches,m1.fifo_waiter_timeouts-m0.fifo_waiter_timeouts,m1.early_wake_batches-m0.early_wake_batches,m1.early_wake_workers-m0.early_wake_workers);
#endif
 if(case_mix){
   reply_line(business_cache,"FULL MFMIX seq=%u mix=%u sig_rc=%d sig_state=%u signal_us=%llu lock_rc=%d lock_state=%u lock_us=%llu unlock_rc=%d unlock_state=%u unlock_us=%llu\n",
    seq,case_mix,mixed.sig_rc,mixed.sig_state,(unsigned long long)mixed.sig_us,mixed.lock_rc,mixed.lock_state,(unsigned long long)mixed.lock_us,mixed.unlock_rc,mixed.unlock_state,(unsigned long long)mixed.unlock_us);
   if(mixed.sig_rc!=WILL_OK||mixed.sig_state!=WILL_DSYNC_SIGNALLED||(case_mix==2&&
      (mixed.lock_rc!=WILL_OK||mixed.lock_state!=WILL_DSYNC_GRANTED||mixed.unlock_rc!=WILL_OK||mixed.unlock_state!=WILL_DSYNC_RELEASED)))fail("mixed sync result");
 }
 unsigned ld=after_l-before_l,st=after_s-before_s,re=after_r-before_r;
 reply_line(business_cache,"FULL MFCASE seq=%u mode=%u mix=%u width=%u idle_deny=%u parked_deny=%u us=%lld joint_us=%lld gate_us=%lld first_tail_us=%lld loads=%u stores=%u restores=%u pc=%08lx expected_pc=%08lx\n",
   seq,mode,case_mix,workers,(unsigned)idle_deny,(unsigned)parked_deny,(long long)(end-start),(long long)(joint_end-start),(long long)(release_us-start),(long long)(last_first-release_us),ld,st,re,
   (unsigned long)pc,(unsigned long)mf_load_pc);
 if(!idle_deny||!parked_deny||ld!=(mode==MODE_DENY?3u:workers)||st!=0||re!=workers||pc!=(uintptr_t)mf_load_pc)fail("actual fault counters or source PC");
 for(unsigned i=0;i<workers;i++)worker_delete_sems(&work[i]);
}
static void never_body(const will_mem_ref_t *r,size_t n,void *ctx){(void)r;(void)n;(*(unsigned*)ctx)++;}
static void negative(const char *cmd){unsigned p,g;char extra;
 if(sscanf(cmd,"STALE %u:%u %c",&p,&g,&extra)!=2||!g)fail("stale parse");
 will_mem_ref_t r;if(!parse_ref(p,g,&r))fail("stale ref");r.generation^=UINT32_C(0x80000000);if(!r.generation)r.generation=1;
 unsigned entered=0,l,s,before,after;uintptr_t pc;will_pair_fault_sample(&l,&s,&before,&pc);
 will_status_t rc=will_vmem_run_refs(memory(),&r,1,2000,never_body,&entered);will_pair_fault_sample(&l,&s,&after,&pc);
 bool deny=scope_readback(0,false);
 cache_begin(business_cache,RC_STALE,1);
 reply_line(business_cache,"FULL MFSTALE rc=%d entered=%u restores=%u deny=%u\n",rc,entered,after-before,(unsigned)deny);
 if(rc==WILL_OK||entered||after!=before||!deny)fail("stale entered");}
#ifdef WILL_FLOW_TRACE
enum { FT_TASK_CAP=1024,FT_FAULT_CAP=128 };
static will_ft_event_t *ft_task;
static will_ft_event_t ft_fault[FT_FAULT_CAP];
static unsigned ft_id;
static void trace_arm_command(unsigned tag){
 if(!tag||ft_id)fail("trace arm identity");
 if(!ft_task)ft_task=heap_caps_calloc(FT_TASK_CAP,sizeof(*ft_task),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 if(!ft_task||!will_ft_arm(ft_task,FT_TASK_CAP,ft_fault,FT_FAULT_CAP))fail("trace arm");
 ft_id=tag;printf("FULL MFTRACE_ARM sid=%u node=%u\n",ft_id,id);
}
static void trace_dump_command(unsigned tag){
 if(!ft_id||tag!=ft_id||!will_ft_stop())fail("trace stop not quiescent");
 for(unsigned kind=0;kind<2;kind++){
  will_ft_view_t out={0};if(!will_ft_view(kind!=0,&out))fail("trace view");
  for(unsigned i=0;i<out.count;i++){const will_ft_event_t *x=&out.records[i];
   printf("FULL MFTRACE sid=%u node=%u kind=%u index=%u ts=%lu id=%lu seq=%lu aux=%lu ev=%u type=%u peer=%u flags=%u\n",
     tag,id,kind,i,(unsigned long)x->us,(unsigned long)x->id,(unsigned long)x->seq,(unsigned long)x->aux,(unsigned)x->event,(unsigned)x->type,(unsigned)x->peer,(unsigned)x->flags);
   if((i&15u)==15u)vTaskDelay(1);
  }
  printf("FULL MFTRACE_END sid=%u node=%u kind=%u count=%lu dropped=%lu\n",tag,id,kind,(unsigned long)out.count,(unsigned long)out.dropped);
 }
 ft_id=0;printf("FULL MFTRACE_DONE sid=%u node=%u\n",tag,id);
}
#endif
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 unsigned hardware=(unsigned)mmu_ll_get_page_size(0);
 if(hardware!=16384||CONFIG_MMU_PAGE_SIZE!=16384)fail("actual MMU geometry");
 /* Read all slots, including the lower-priority TOR geometry and lock state.
  * Diagnostic only: never write or clear a PMA CSR here. */
#define MF_PMA_DIAG(N) do {unsigned cfg=(unsigned)RV_READ_CSR(CSR_PMACFG(N)); \
  printf("FULL PMASLOT slot=%u cfg=%08x addr=%08x locked=%u enabled=%u match=%u\n",(unsigned)(N),cfg, \
    (unsigned)RV_READ_CSR(CSR_PMAADDR(N)),(unsigned)((cfg&PMA_L)!=0), \
    (unsigned)((cfg&PMA_EN)!=0),cfg>>30);} while(0)
 MF_PMA_DIAG(0);MF_PMA_DIAG(1);MF_PMA_DIAG(2);MF_PMA_DIAG(3);
 MF_PMA_DIAG(4);MF_PMA_DIAG(5);MF_PMA_DIAG(6);MF_PMA_DIAG(7);
 MF_PMA_DIAG(8);MF_PMA_DIAG(9);MF_PMA_DIAG(10);MF_PMA_DIAG(11);
 MF_PMA_DIAG(12);MF_PMA_DIAG(13);MF_PMA_DIAG(14);MF_PMA_DIAG(15);
#undef MF_PMA_DIAG
 /* Read each exact guard precondition before touching PMA or PSRAM. Logs
  * distinguish a locked legacy boot PMA layout from allocation failure. */
 const unsigned expected_cfg=PMA_NAPOT|PMA_L|PMA_EN|PMA_R|PMA_W|PMA_X;
 const unsigned expected_addr=(SOC_IROM_LOW|((SOC_IROM_HIGH-SOC_IROM_LOW)/2-1))>>2;
 printf("FULL PMA_DIAG hw=%u entries=%u expected_cfg=%08x expected_addr=%08x cfg7=%08x addr7=%08x cfg12=%08x addr12=%08x cfg13=%08x addr13=%08x cfg14=%08x addr14=%08x cfg15=%08x addr15=%08x\n",
     hardware,(unsigned)SOC_MMU_ENTRY_NUM,expected_cfg,expected_addr,
     (unsigned)RV_READ_CSR(CSR_PMACFG(7)),(unsigned)RV_READ_CSR(CSR_PMAADDR(7)),
     (unsigned)RV_READ_CSR(CSR_PMACFG(12)),(unsigned)RV_READ_CSR(CSR_PMAADDR(12)),
     (unsigned)RV_READ_CSR(CSR_PMACFG(13)),(unsigned)RV_READ_CSR(CSR_PMAADDR(13)),
     (unsigned)RV_READ_CSR(CSR_PMACFG(14)),(unsigned)RV_READ_CSR(CSR_PMAADDR(14)),
     (unsigned)RV_READ_CSR(CSR_PMACFG(15)),(unsigned)RV_READ_CSR(CSR_PMAADDR(15)));
 fflush(stdout);
 va=will_pair_guard_prepare_range();if(!va){puts("FULL MFREADY_BLOCKED manual=1 run_disabled=1 reason=pma_layout_or_backing");fail("reserve hardware range");}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
 unsigned mf=1;
#else
 unsigned mf=0;
#endif
 printf("FULL MFREADY va=%08lx config=%u hardware=%u manual=1 multi=%u\n",(unsigned long)va,(unsigned)CONFIG_MMU_PAGE_SIZE,hardware,mf);
 char cmd[180],ms[13],ps[33],ls[33],extra;unsigned long long e;
 line(cmd,sizeof(cmd));
 if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %c",&id,ms,ps,ls,&e,&extra)!=5||id<1||id>2||!e||
     !dehex(ms,peer_mac,6)||!dehex(ps,pmk,16)||!dehex(ls,lmk,16)||!will_pair_guard_mode(6))fail("arming");
 memset(cmd,0,sizeof(cmd));memset(ps,0,sizeof(ps));memset(ls,0,sizeof(ls));epoch=e;incarnation=epoch-id+1;
 business_cache=heap_caps_calloc(1,sizeof(*business_cache),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 stat_cache=heap_caps_calloc(1,sizeof(*stat_cache),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
 if(!business_cache||!stat_cache)fail("reply cache");
 main_wake=xSemaphoreCreateBinaryStatic(&main_buffer);
 sig_sem=xSemaphoreCreateBinaryStatic(&sig_buf);mutex_sem=xSemaphoreCreateBinaryStatic(&mutex_buf);
 sig_done=xSemaphoreCreateBinaryStatic(&sig_done_buf);mutex_done=xSemaphoreCreateBinaryStatic(&mutex_done_buf);
 if(!main_wake||!sig_sem||!mutex_sem||!sig_done||!mutex_done||
  xTaskCreate(owner,"mf_owner",RUNTIME_STACK,NULL,5,NULL)!=pdPASS||
  xTaskCreate(signal_worker,"mf_signal",STACK,NULL,6,NULL)!=pdPASS||
  xTaskCreate(mutex_worker,"mf_mutex",STACK,NULL,6,NULL)!=pdPASS)fail("owner or sync workers launch");
 for(;;){line(cmd,sizeof(cmd));if(!atomic_load(&online)){puts("FULL WAIT offline");continue;}
  if(!strcmp(cmd,"SESSION"))
   printf("FULL MFSESSION node=%u epoch=%llu seq=%u multi=%u policy=%u fifo=%u bundle=%u early=%u fast=%u floor=%u allocated=%u online=%u\n",id,(unsigned long long)epoch,last_seq,profile_multi,profile_policy,profile_fifo,profile_bundle,profile_early,profile_fast,profile_floor,nalloc,(unsigned)atomic_load(&online));
  else if(!strcmp(cmd,"ALLOC"))allocate();
  else if(!strcmp(cmd,"STAT"))stat_command(0);
  else if(!strncmp(cmd,"STAT ",5)){unsigned sid;char ex;if(sscanf(cmd,"STAT %u %c",&sid,&ex)!=1||!sid)fail("stat args");stat_command(sid);}
  else if(!strncmp(cmd,"PROFILE ",8))profile_command(cmd);
  else if(!strncmp(cmd,"LAST ",5)){unsigned kind,tag;char ex;if(sscanf(cmd,"LAST %u %u %c",&kind,&tag,&ex)!=2||!tag)fail("LAST args");
    cache_replay(kind==RC_STAT?stat_cache:business_cache,kind,tag);}

#ifdef WILL_FLOW_TRACE
  else if(!strncmp(cmd,"TRACEARM ",9)){unsigned t;char ex;if(sscanf(cmd,"TRACEARM %u %c",&t,&ex)!=1)fail("trace arm args");trace_arm_command(t);}
  else if(!strncmp(cmd,"TRACEDUMP ",10)){unsigned t;char ex;if(sscanf(cmd,"TRACEDUMP %u %c",&t,&ex)!=1)fail("trace dump args");trace_dump_command(t);}
#endif
  else if(!strncmp(cmd,"SET ",4)||!strncmp(cmd,"SET1 ",5))initialize(cmd);
  else if(!strncmp(cmd,"CASE ",5)||!strncmp(cmd,"BCASE ",6))mfcase(cmd);
  else if(!strncmp(cmd,"STALE ",6))negative(cmd);
  else fail("unknown command");
 }
}
