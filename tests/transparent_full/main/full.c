/* Two independent, manually armed ESP32-C61; actual WCP and WDSM ownership.
 * No Flash service, nvs_flash_init, persistent pairing, or code cache. */
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/mm/pair_guard.h"
#ifdef WILL_P2_FOOTER_BENCH
#include "p2_code_bench.h"
#endif
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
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
static will_mem_ref_t refs[256], provisional;
static StaticSemaphore_t alloc_buffer;
static SemaphoreHandle_t alloc_wake;
static will_status_t alloc_status;
static unsigned alloc_page;
static bool fill_started;
static bool p0_mode=true;
/* 0: production deadline optimized; 1: deadline + old scan; 2: 1ms tick + old scan. */
static unsigned owner_policy;
static void stop(void){fflush(stdout);for(;;)vTaskDelay(pdMS_TO_TICKS(1000));}
static void line(char *s,size_t n){size_t k=0;for(;;){int c=getchar();if(c==EOF){clearerr(stdin);vTaskDelay(1);continue;}
 if(c=='\n'||c=='\r'){if(k){s[k]=0;return;}continue;}if(k+1<n)s[k++]=c;else{puts("FULL FAIL oversized command");stop();}}}
static bool dehex(const char *s,uint8_t *out,unsigned n){if(strlen(s)!=n*2)return false;
 for(unsigned i=0;i<n;i++){unsigned v;char a[3]={s[2*i],s[2*i+1],0};if(sscanf(a,"%2x",&v)!=1||strspn(a,"0123456789ABCDEFabcdef")!=2)return false;out[i]=(uint8_t)v;}return true;}
static void tick(will_wcp_t *net,uint64_t now,void *ctx){(void)net;(void)ctx;will_runtime_update(rt,now);
 bool live=will_runtime_state(rt)==WILL_RUNTIME_ACTIVE && will_mem_peer_online(will_runtime_memory(rt));
 if(live && !atomic_exchange(&online,true)){printf("FULL ONLINE node=%u\n",id);fflush(stdout);}
 if(!live && atomic_exchange(&online,false)){printf("FULL OFFLINE node=%u\n",id);fflush(stdout);}}
static void owner(void *arg){(void)arg;static will_wcp_espnow_config_t radio;
 radio.channel=6;radio.secure=true;radio.peer_count=1;radio.phy_policy=WILL_ESPNOW_PHY_PROFILE;memcpy(radio.pmk,pmk,16);
 will_net_profile_t inherit={0};if(!will_net_profile_resolve(&inherit,&radio.profile) ||
 radio.profile.control.phy!=WILL_NET_HT20_72M2 || radio.profile.data.phy!=WILL_NET_HT20_72M2){puts("FULL FAIL PHY profile");stop();}
 will_wcp_config_t net={.local_id=id,.secure=true,.epoch=epoch,.frame_limit=1470,.peer_count=1};
 net.credit_wait=will_net_credit_deployment(&radio.profile,WILL_ESPNOW_PHY_PROFILE,false,true,false);
 net.peers[0].id=3-id;net.peers[0].encrypted=true;memcpy(net.peers[0].mac,peer_mac,6);memcpy(net.peers[0].lmk,lmk,16);radio.peers[0]=net.peers[0];
 net.transport=will_wcp_espnow_transport(&radio);
 will_runtime_config_t config={.network=net,.master=1,.roster=3,.base=va,.page_size=4096,.job_priority=3,.peer_pages=true,.transparent_peer_pages=p0_mode,.scan_all_deadlines=owner_policy!=0};
#ifdef WILL_P2_FOOTER_BENCH
 if(!p2_code_config(&config,id)){puts("FULL FAIL P2 config");stop();}
#endif
 rt=will_runtime_open(&config);if(!rt){puts("FULL FAIL runtime open");stop();}
 printf("FULL BOUND node=%u va=%08lx secure=1 frame=1470 phy=HT20_72.2\n",id,(unsigned long)va);fflush(stdout);
 if(owner_policy==2){while(will_wcp_espnow_step(will_runtime_transport(rt),tick,NULL)){}}
 else{while(will_wcp_espnow_until(will_runtime_transport(rt),tick,NULL,will_runtime_prepare_wait(rt))){}}
 puts("FULL FAIL transport stopped");stop();}

static void allocated(will_status_t st,will_page_id_t page,void *arg){(void)arg;alloc_status=st;alloc_page=page;xSemaphoreGive(alloc_wake);}
static void alloc_cb(will_runtime_t *r,void *arg){(void)arg;will_status_t s=will_mem_alloc(will_runtime_memory(r),4096,&provisional,10000,allocated,NULL);if(s!=WILL_OK)allocated(s,0,NULL);}
static void fill(void){
 if(id!=1||fill_started){puts("FULL FAIL fill phase");return;}fill_started=true;
 unsigned count=0;int64_t t=esp_timer_get_time();
 for(unsigned i=0;i<256;++i){
  provisional=(will_mem_ref_t){0};
  if(will_runtime_post(rt,alloc_cb,NULL)!=WILL_OK){puts("FULL FAIL alloc post");return;}
  if(xSemaphoreTake(alloc_wake,pdMS_TO_TICKS(12000))!=pdTRUE){puts("FULL FAIL alloc callback");stop();}
  if(alloc_status!=WILL_OK||alloc_page>=256||provisional.address!=va+4096u*alloc_page||!provisional.generation||refs[alloc_page].generation){
   printf("FULL FAIL alloc status=%d page=%u completed=%u\n",alloc_status,alloc_page,count);return;}
  refs[alloc_page]=provisional;++count;
  printf("FULL ALLOC page=%u gen=%lu va=%08lx\n",alloc_page,(unsigned long)provisional.generation,(unsigned long)provisional.address);
 }
 printf("FULL FILLED pages=%u us=%lld\n",count,(long long)(esp_timer_get_time()-t));
}
static void stats(will_runtime_t *r,void *arg){(void)arg;unsigned grants,revokes,cycles,l,s,rest;uintptr_t pc;bool active;
 will_pair_guard_sample(&grants,&revokes,&cycles,&active);will_pair_fault_sample(&l,&s,&rest,&pc);
 will_wdsm_peer_stats_t a={0};if(!will_wdsm_peer_stats(will_runtime_memory(r),&a)){puts("FULL FAIL statistics");return;}
 printf("FULL STAT node=%u acquired=%llu published=%llu taken=%llu data_tx=%llu frozen=%u loads=%u stores=%u restores=%u active=%u grants=%u revokes=%u max_mask_cycles=%u\n",id,(unsigned long long)a.acquired,(unsigned long long)a.published,(unsigned long long)a.taken,(unsigned long long)a.data_tx,(unsigned)a.frozen,l,s,rest,(unsigned)active,grants,revokes,cycles);
 if(p0_mode){unsigned f[3],n[3];bool deny=false;if(!will_pair_guard_range_sample(f,n,&deny)||!deny||n[0]||n[1]||n[2]){puts("FULL FAIL scope grants survived");return;}
 printf("FULL DENY node=%u wide=%u c0=%u c1=%u c2=%u\n",id,(unsigned)deny,n[0],n[1],n[2]);}else printf("FULL NOGUARD node=%u\n",id);
 will_runtime_owner_stats_t os={0};will_runtime_owner_stats(r,&os);
 printf("FULL OWNER node=%u policy=%u calls=%llu max_gap_ms=%llu transport=%llu dirty=%llu idle=%llu prepare=%llu cached=%llu\n",id,owner_policy,(unsigned long long)os.calls,(unsigned long long)os.max_gap_ms,(unsigned long long)os.transport_dirty_updates,(unsigned long long)os.explicit_dirty_updates,(unsigned long long)os.idle_updates,(unsigned long long)os.prepare_wait_calls,(unsigned long long)os.deadline_cached_updates);
 printf("FULL POLLS node=%u s0=%llu s1=%llu s2=%llu s3=%llu s4=%llu s5=%llu s6=%llu\n",id,(unsigned long long)os.service_polls[0],(unsigned long long)os.service_polls[1],(unsigned long long)os.service_polls[2],(unsigned long long)os.service_polls[3],(unsigned long long)os.service_polls[4],(unsigned long long)os.service_polls[5],(unsigned long long)os.service_polls[6]);
 printf("FULL SCANS node=%u s0=%llu s1=%llu s2=%llu s3=%llu s4=%llu s5=%llu s6=%llu\n",id,(unsigned long long)os.deadline_scans[0],(unsigned long long)os.deadline_scans[1],(unsigned long long)os.deadline_scans[2],(unsigned long long)os.deadline_scans[3],(unsigned long long)os.deadline_scans[4],(unsigned long long)os.deadline_scans[5],(unsigned long long)os.deadline_scans[6]);
 printf("FULL SKIPS node=%u s0=%llu s1=%llu s2=%llu s3=%llu s4=%llu s5=%llu s6=%llu\n",id,(unsigned long long)os.deadline_skips[0],(unsigned long long)os.deadline_skips[1],(unsigned long long)os.deadline_skips[2],(unsigned long long)os.deadline_skips[3],(unsigned long long)os.deadline_skips[4],(unsigned long long)os.deadline_skips[5],(unsigned long long)os.deadline_skips[6]);
 will_wcp_stats_t w={0};will_wcp_stats(will_runtime_transport(r),&w);
 printf("FULL NET node=%u tx=%llu rx=%llu retries=%llu auth_fail=%llu drops=%llu p2p_implicit_ack_tx=%llu p2p_implicit_ack_rx=%llu\n",id,(unsigned long long)w.tx_frames,(unsigned long long)w.rx_frames,(unsigned long long)w.retries,(unsigned long long)w.auth_failed,(unsigned long long)w.rx_dropped,(unsigned long long)w.p2p_implicit_ack_tx,(unsigned long long)w.p2p_implicit_ack_rx);
}
static uint32_t value(unsigned pg,unsigned i,unsigned ver){return UINT32_C(0x12345678)^(pg*UINT32_C(0x01030107))^(i*UINT32_C(0x9e3779b9))^(ver*UINT32_C(0xdeadbeef));}
typedef struct{unsigned op,version,count,errors,n[2],loads[2],stores[2],restores[2];uint32_t hash[2];uintptr_t pc[2];int64_t pass_us[2];unsigned first[2][3],span[2][3];bool wide[2],csr[2];} job_t;
static void application(const will_mem_ref_t *rs,size_t count,void *ctx){job_t *j=ctx;
 if(j->op==4){volatile uint32_t *p=(volatile uint32_t *)(uintptr_t)rs[0].address;uint32_t x=*p;j->hash[0]=x;j->n[0]=1;return;}
 bool contiguous=true;for(size_t t=0;t<count;t++)if(rs[t].address!=rs[0].address+t*4096u)contiguous=false;
 volatile uint32_t *array=(volatile uint32_t *)(uintptr_t)rs[0].address;
 for(unsigned k=0;k<2;++k){unsigned l,s,r;uintptr_t pc;
  will_pair_fault_sample(&l,&s,&r,&pc);uint32_t hash=2166136261u;int64_t pass_start=esp_timer_get_time();
  for(size_t t=0;t<count;++t){const unsigned pg=(unsigned)((rs[t].address-va)/4096u);volatile uint32_t *v=contiguous?array+t*1024u:(volatile uint32_t *)(uintptr_t)rs[t].address;
   for(unsigned i=0;i<1024;++i){uint32_t expected=value(pg,i,j->version),actual;
    if(j->op==1){if(!k)v[i]=expected;actual=v[i];}
    else if(j->op==2){if(!k){actual=v[i];if(actual!=expected)++j->errors;v[i]=value(pg,i,j->version+1);}actual=v[i];expected=value(pg,i,j->version+1);}
    else actual=v[i];
    if(actual!=expected)++j->errors;
    hash=(hash^actual)*16777619u;++j->n[k];
   }
  }
  j->pass_us[k]=esp_timer_get_time()-pass_start;unsigned l1,s1,r1;will_pair_fault_sample(&l1,&s1,&r1,&pc);j->loads[k]=l1-l;j->stores[k]=s1-s;j->restores[k]=r1-r;j->pc[k]=pc;j->hash[k]=hash;
  j->csr[k]=will_pair_guard_range_sample(j->first[k],j->span[k],&j->wide[k]);
 }
}
typedef struct{unsigned seq;uint32_t sig;job_t j;will_status_t rc;unsigned nl,ns,nr;int64_t us;} last_t;
static last_t last;
static void emit_last(bool replay){
 const job_t *j=&last.j;unsigned seq=last.seq;
 if(j->op==4){printf("FULL NEG node=%u seq=%u replay=%u refsig=%08lx status=%d n=%u loads=%u stores=%u restores=%u us=%lld\n",id,seq,(unsigned)replay,(unsigned long)last.sig,last.rc,j->n[0],last.nl,last.ns,last.nr,(long long)last.us);return;}
 printf("FULL STEP node=%u seq=%u replay=%u refsig=%08lx op=%u version=%u pages=%u status=%d n0=%u n1=%u errors=%u hash0=%08lx hash1=%08lx l0=%u s0=%u r0=%u l1=%u s1=%u r1=%u pc0=%08lx pc1=%08lx us=%lld pass0_us=%lld pass1_us=%lld\n",id,seq,(unsigned)replay,(unsigned long)last.sig,j->op,j->version,j->count,last.rc,j->n[0],j->n[1],j->errors,(unsigned long)j->hash[0],(unsigned long)j->hash[1],j->loads[0],j->stores[0],j->restores[0],j->loads[1],j->stores[1],j->restores[1],(unsigned long)j->pc[0],(unsigned long)j->pc[1],(long long)last.us,(long long)j->pass_us[0],(long long)j->pass_us[1]);
 for(unsigned k=0;k<2;k++)printf("FULL SPAN node=%u seq=%u replay=%u pass=%u csr=%u wide=%u f0=%u c0=%u f1=%u c1=%u f2=%u c2=%u\n",id,seq,(unsigned)replay,k,(unsigned)j->csr[k],(unsigned)j->wide[k],j->first[k][0],j->span[k][0],j->first[k][1],j->span[k][1],j->first[k][2],j->span[k][2]);
}
static void last_command(const char *cmd){unsigned seq;char extra;if(sscanf(cmd,"LAST %u %c",&seq,&extra)!=1||!seq||seq!=last.seq){puts("FULL FAIL LAST sequence");return;}emit_last(true);}
static void execute(char *cmd){unsigned seq,op,ver,n;int used;
 if(sscanf(cmd,"DO %u %u %u %u %n",&seq,&op,&ver,&n,&used)!=4||!seq||seq!=last.seq+1u||op<1||op>4||!ver||!n||n>16){puts("FULL FAIL command or sequence");return;}
 will_mem_ref_t rs[16];char *p=cmd+used;uint32_t sig=2166136261u;
 for(unsigned i=0;i<n;++i){unsigned pg,gen;int k;if(sscanf(p,"%u:%u %n",&pg,&gen,&k)!=2||pg>=256||!gen){puts("FULL FAIL ref parse");return;}p+=k;
 if(id==1&&op!=4&&refs[pg].generation!=gen){puts("FULL FAIL ref identity");return;}
 rs[i]=(will_mem_ref_t){.address=va+4096u*pg,.generation=gen};sig=(sig^pg)*16777619u;sig=(sig^gen)*16777619u;}
 if(*p){puts("FULL FAIL ref trailer");return;}
 job_t j={.op=op,.version=ver,.count=n};unsigned nl,ns,nr,al,as,ar;uintptr_t npc;will_pair_fault_sample(&nl,&ns,&nr,&npc);int64_t t=esp_timer_get_time();
 will_status_t rc=will_vmem_run_refs(will_runtime_memory(rt),rs,n,10000,application,&j);t=esp_timer_get_time()-t;
 will_pair_fault_sample(&al,&as,&ar,&npc);
 last=(last_t){.seq=seq,.sig=sig,.j=j,.rc=rc,.nl=al-nl,.ns=as-ns,.nr=ar-nr,.us=t};emit_last(false);
 if(op==4){if(rc==WILL_OK||j.n[0]||ar!=nr)puts("FULL FAIL negative accepted");return;}
 if(rc!=WILL_OK||!j.csr[0]||!j.csr[1]||!j.wide[0]||!j.wide[1]||j.n[0]!=n*1024u||j.n[1]!=n*1024u||j.errors||j.restores[0]!=j.loads[0]+j.stores[0]||j.restores[1]!=j.loads[1]+j.stores[1])puts("FULL FAIL execution");
}
static will_mem_ref_t copy_ref;
static unsigned copy_page;
static uint32_t copy_word;
static bool copy_fetch;
static void copy_done(will_status_t rc,void *ctx){(void)ctx;printf("FULL COPY node=%u fetch=1 status=%d value=%08lx expected=%08lx\n",id,rc,(unsigned long)copy_word,(unsigned long)value(copy_page,1,1));xSemaphoreGive(alloc_wake);}
static void copy_cb(will_runtime_t *r,void *ctx){(void)ctx;will_wdsm_memory_t *m=will_runtime_memory(r);
 if(copy_fetch){copy_word=0;will_status_t rc=will_mem_fetch(m,copy_ref,4,&copy_word,4,5000,copy_done,NULL);if(rc!=WILL_OK)copy_done(rc,NULL);return;}
 uint32_t old=0,test=0,final=0,expect=value(copy_page,1,1),changed=expect^UINT32_C(0x5a5aa5a5);will_status_t rd=will_mem_read(m,copy_ref,4,&old,4),wr=WILL_ERR_INVALID,check=WILL_ERR_INVALID,restore=WILL_ERR_INVALID,verify=WILL_ERR_INVALID;
 if(rd==WILL_OK&&old==expect){wr=will_mem_write(m,copy_ref,4,&changed,4);if(wr==WILL_OK){check=will_mem_read(m,copy_ref,4,&test,4);restore=will_mem_write(m,copy_ref,4,&old,4);if(restore==WILL_OK)verify=will_mem_read(m,copy_ref,4,&final,4);}}
 printf("FULL COPY node=%u fetch=0 read=%d write=%d check=%d restore=%d verify=%d old=%08lx changed=%08lx final=%08lx expected=%08lx\n",id,rd,wr,check,restore,verify,(unsigned long)old,(unsigned long)test,(unsigned long)final,(unsigned long)expect);xSemaphoreGive(alloc_wake);
}
static void copy_command(const char *cmd){unsigned fetch,pg,gen;char extra;if(sscanf(cmd,"COPY %u %u %u %c",&fetch,&pg,&gen,&extra)!=3||fetch>1||pg>=256||!gen||id!=(fetch?2u:1u)){puts("FULL FAIL copy command");return;}copy_ref=(will_mem_ref_t){.address=va+4096u*pg,.generation=gen};copy_page=pg;copy_fetch=fetch!=0;if(will_runtime_post(rt,copy_cb,NULL)!=WILL_OK){puts("FULL FAIL copy post");return;}if(xSemaphoreTake(alloc_wake,pdMS_TO_TICKS(7000))!=pdTRUE){puts("FULL FAIL copy timeout");stop();}}
static will_mem_ref_t lock_ref;
static bool lock_on;
static void lock_cb(will_runtime_t *r,void *arg){(void)arg;will_status_t rc=will_mem_peer_lock(will_runtime_memory(r),lock_ref,lock_on);printf("FULL LOCK node=%u status=%d locked=%u\n",id,rc,(unsigned)lock_on);}
static void lock_command(const char *cmd){unsigned pg,gen,locking;char extra;if(sscanf(cmd,"LOCK %u %u %u %c",&pg,&gen,&locking,&extra)!=3||pg>=256||!gen||locking>1){puts("FULL FAIL lock command");return;}lock_ref=(will_mem_ref_t){.address=va+4096u*pg,.generation=gen};lock_on=locking!=0;if(will_runtime_post(rt,lock_cb,NULL)!=WILL_OK)puts("FULL FAIL lock post");}
void app_main(void){
 esp_log_level_set("wifi",ESP_LOG_WARN);esp_log_level_set("wifi_init",ESP_LOG_WARN);setvbuf(stdin,NULL,_IONBF,0);setvbuf(stdout,NULL,_IONBF,0);
 char cmd[240],mac_s[13],pmk_s[33],lmk_s[33],trailer;unsigned long long e;
#ifdef WILL_P2_FOOTER_BENCH
 puts("FULL SELECT manual=1 p0=1 p2=1");line(cmd,sizeof(cmd));
 if(!strcmp(cmd,"MODE P0"))p0_mode=true;
 else if(!strcmp(cmd,"MODE P0 LEGACY")){p0_mode=true;owner_policy=1;}
 else if(!strcmp(cmd,"MODE P0 TICK")){p0_mode=true;owner_policy=2;}
 else if(!strcmp(cmd,"MODE P2"))p0_mode=false;
 else if(!strcmp(cmd,"MODE P2 LEGACY")){p0_mode=false;owner_policy=1;}
 else if(!strcmp(cmd,"MODE P2 TICK")){p0_mode=false;owner_policy=2;}
 else{puts("FULL FAIL mode selection");stop();}
#endif
 if(p0_mode){va=will_pair_guard_prepare_range();if(!va){puts("FULL FAIL reservation/CSR geometry");stop();}
 printf("FULL READY va=%08lx mmu=16384 manual=1\n",(unsigned long)va);}
 else{va=0x10000000u;printf("FULL READY_CODE logical=%08lx manual=1 no_guard=1\n",(unsigned long)va);}
 line(cmd,sizeof(cmd));if(sscanf(cmd,"RUN %u %12s %32s %32s %llu %c",&id,mac_s,pmk_s,lmk_s,&e,&trailer)!=5||id<1||id>2||!e||!dehex(mac_s,peer_mac,6)||!dehex(pmk_s,pmk,16)||!dehex(lmk_s,lmk,16)||(p0_mode&&!will_pair_guard_mode(6))){puts("FULL FAIL arming");stop();}
 memset(cmd,0,sizeof(cmd));memset(pmk_s,0,sizeof(pmk_s));memset(lmk_s,0,sizeof(lmk_s));epoch=e;
 alloc_wake=xSemaphoreCreateBinaryStatic(&alloc_buffer);if(!alloc_wake){puts("FULL FAIL semaphore");stop();}
 if(xTaskCreate(owner,"will_full_owner",12288,NULL,5,NULL)!=pdPASS){puts("FULL FAIL owner launch");stop();}
 for(;;){line(cmd,sizeof(cmd));if(!atomic_load(&online)){puts("FULL WAIT offline");continue;}
 if(!strcmp(cmd,"STAT")){if(will_runtime_post(rt,stats,NULL)!=WILL_OK)puts("FULL FAIL stats queue");}
 else if(p0_mode&&!strcmp(cmd,"FILL"))fill();else if(p0_mode&&!strncmp(cmd,"DO ",3))execute(cmd);else if(p0_mode&&!strncmp(cmd,"LAST ",5))last_command(cmd);else if(p0_mode&&!strncmp(cmd,"COPY ",5))copy_command(cmd);else if(p0_mode&&!strncmp(cmd,"LOCK ",5))lock_command(cmd);
#ifdef WILL_P2_FOOTER_BENCH
 else if(p2_code_command(rt,id,cmd)){}
#endif
 else puts("FULL FAIL unknown command");}
}
