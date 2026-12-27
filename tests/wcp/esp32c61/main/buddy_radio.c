/* Two-node sparse-window lab probe. Credentials stay in the local WCP profile. */
#include "runtime_probe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "willos/mmu/window.h"
#include "willos/runtime/transport.h"
#include <stdatomic.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>

enum { SIZE=8192, PAGE=65536 };
typedef struct {
    will_runtime_t *runtime;
    will_mem_ref_t ref;
    uint8_t id;
    uint64_t start, next_poll;
    unsigned misses;
    uint8_t last;
    bool ready, fetching;
    bool pending, allocated, launched, finished;
    atomic_int task_state;
    bool body_ok; /* written only by the application worker */
} probe_t;
static void fill(void *ptr, uint32_t n, void *ctx) {
    if(n!=SIZE) { puts("buddy_radio,fill,FAIL,size"); ((probe_t *)ctx)->body_ok=false; return; }
    for (unsigned i=0;i<n;i++) ((uint8_t *)ptr)[i]=(uint8_t)(i*13u+7u);
    puts("buddy_radio,fill,PASS,8192");
}
static void verify(void *ptr, uint32_t n, void *ctx) {
    if(n!=SIZE) { puts("buddy_radio,verify,FAIL,size"); ((probe_t *)ctx)->body_ok=false; return; }
    int64_t t=esp_timer_get_time();
    uint8_t first=*(volatile uint8_t *)ptr;
    int64_t fault_us=esp_timer_get_time()-t;
    unsigned bad=first!=7;
    for(unsigned i=1;i<n;i++) if(((volatile uint8_t *)ptr)[i]!=(uint8_t)(i*13u+7u)) bad++;
    printf("buddy_radio,bytes,%s,size=%" PRIu32 ",bad=%u,first_fault_us=%lld,verify_us=%lld\n",bad?"FAIL":"PASS",n,bad,(long long)fault_us,(long long)(esp_timer_get_time()-t));
    if(bad) ((probe_t *)ctx)->body_ok=false;
}
static void worker(void *arg) {
    probe_t *p=arg; will_wdsm_memory_t *m=will_runtime_memory(p->runtime);
    p->body_ok=true;
    int64_t t=esp_timer_get_time();
    will_status_t status=p->id==2 ? will_vmem_run_pinned(m,p->ref,10000,fill,p) : will_vmem_run(m,p->ref,10000,verify,p);
    int ok=status==WILL_OK && p->body_ok;
    printf("buddy_radio,worker,%u,%s,status=%d,total_us=%lld\n",p->id,ok?"PASS":"FAIL",status,(long long)(esp_timer_get_time()-t));
    atomic_store(&p->task_state,ok?1:-1); vTaskDelete(NULL);
}
static void alloc_done(will_status_t status, will_page_id_t page, void *ctx) {
    probe_t *p=ctx; p->pending=false;
    if(status==WILL_OK && page==0) { p->allocated=true; printf("buddy_radio,alloc,PASS,address=%08lx\n",(unsigned long)p->ref.address); }
    else { printf("buddy_radio,alloc,FAIL,status=%d,page=%u\n",status,(unsigned)page); p->finished=true; }
}
/* A successful fetch of the final pattern byte signals completion of the
 * owner's initialization. It is a read-only snapshot, not an acquisition. */
static void ready_done(will_status_t status, void *ctx) {
    probe_t *p=ctx;
    p->fetching=false;
    p->ready=status==WILL_OK && p->last==(uint8_t)((SIZE-1)*13u+7u);
}
static void tick(will_wcp_t *net,uint64_t now,void *ctx) {
    (void)net; probe_t *p=ctx; will_runtime_update(p->runtime,now); if(!p->start)p->start=now;
    if(p->finished)return;
    if(now-p->start>90000) { printf("buddy_radio,result,%u,FAIL,timeout\n",p->id); p->finished=true; return; }
    if(will_runtime_state(p->runtime)!=WILL_RUNTIME_ACTIVE)return;
    will_page_entry_t page;
    if(will_gaddr_query(will_runtime_addresses(p->runtime),0,&page)!=WILL_OK)return;
    if(p->id==2 && !p->allocated && !p->pending && page.state==WILL_PAGE_FREE) {
        will_status_t s=will_mem_alloc(will_runtime_memory(p->runtime),SIZE,&p->ref,10000,alloc_done,p);
        if(s==WILL_OK)p->pending=true;
        else if(s!=WILL_ERR_BUSY && s!=WILL_ERR_OFFLINE) { printf("buddy_radio,alloc_start,FAIL,%d\n",s); p->finished=true; }
    }
    if(p->id==2 && p->allocated && !p->launched) {
        p->launched=true; if(xTaskCreate(worker,"buddy_fill",8192,p,3,NULL)!=pdPASS) {puts("buddy_radio,task,FAIL");p->finished=true;}
    }
    if(p->id==1 && !p->launched && page.state==WILL_PAGE_OWNED && page.owner==2) {
        p->ref=(will_mem_ref_t){CONFIG_WILL_PSRAM_BASE,page.generation};
        if(!p->ready && !p->fetching && now>=p->next_poll) {
            p->fetching=true;
            p->next_poll=now+100;
            if(will_mem_fetch(will_runtime_memory(p->runtime),p->ref,SIZE-1,
                &p->last,1,1000,ready_done,p)!=WILL_OK) p->fetching=false;
        }
        if(p->ready) {
            p->misses=will_pma_stats().misses;
            p->launched=true; if(xTaskCreate(worker,"buddy_read",8192,p,3,NULL)!=pdPASS) {puts("buddy_radio,task,FAIL");p->finished=true;}
        }
    }
    if(p->id==1 && p->launched && atomic_load(&p->task_state)) {
        printf("buddy_radio,result,1,%s\n",(atomic_load(&p->task_state)>0 && will_pma_stats().misses>p->misses)?"PASS":"FAIL"); p->finished=true;
    }
    if(p->id==2 && p->launched && atomic_load(&p->task_state)<0) {puts("buddy_radio,result,2,FAIL");p->finished=true;}
    if(p->id==2 && p->launched && atomic_load(&p->task_state)>0 && page.state==WILL_PAGE_OWNED && page.owner==1) {
        puts("buddy_radio,result,2,PASS,ownership_moved"); p->finished=true;
    }
}
void bench_runtime(const bench_profile_t *profile) {
    probe_t p={.id=profile->wcp.local_id};
    const will_runtime_config_t c={.network=profile->wcp,.master=profile->master,.roster=profile->roster,
        .base=CONFIG_WILL_PSRAM_BASE,.page_size=PAGE,.fixed_window=true,.job_priority=3};
    if (p.id!=1 && p.id!=2) { puts("buddy_radio,FAIL,profile"); return; }
    p.runtime=will_runtime_open(&c);
    if(!p.runtime) { printf("buddy_radio,result,%u,FAIL,open\n",p.id); return; }
    printf("buddy_radio,start,%u\n",p.id);
    while(will_wcp_espnow_step(will_runtime_transport(p.runtime),tick,&p)) {}
    while(will_runtime_close(p.runtime)==WILL_ERR_BUSY)vTaskDelay(1);
}
