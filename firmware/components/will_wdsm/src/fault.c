#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "memory_internal.h"
#include "willos/wdsm/fault_fifo.h"
#ifdef WILL_FLOW_TRACE
#include "willos/flow_trace.h"
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#include "willos/mm/pair_guard.h"
#include "willos/wdsm/fault_join.h"
#include "riscv/csr.h"
#endif
#include "willos/net/wcp_espnow.h"
#include "riscv/rvruntime-frames.h"
#include <setjmp.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

/* Single core, bounded registered application tasks. The exception vector only
 * saves registers and redirects execution. Both blocking and error unwinding
 * happen after mret, on the original task's local stack. */
enum phase {
    IDLE,
    CLAIMED,
    CHECK,
    RUNNING,
    TRAPPED,
    REQUEST,
    IN_FLIGHT,
    RETRY,
    FAILED,
    END_SCOPE
};
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
extern unsigned will_pair_guard_get_mode(void);
extern bool will_pair_preflight_local(will_wdsm_memory_t *,will_mem_ref_t);
static volatile unsigned loads,stores,restores;
static volatile uintptr_t last_pc;
void will_pair_fault_sample(unsigned *l,unsigned *s,unsigned *r,uintptr_t *pc){*l=loads;*s=stores;*r=restores;*pc=last_pc;}
#endif
typedef struct fault_slot {
    _Atomic unsigned phase;
    TaskHandle_t worker;
    will_mem_ref_t ref;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    bool range;
    unsigned count;
    uintptr_t range_base;
    will_mem_ref_t ordered[256], fault_ref;
    will_version_t generation[256];
#endif
    uint16_t timeout;
    uint32_t bytes;
    will_page_id_t page;
    will_status_t result;
    RvExcFrame saved;
    jmp_buf failure;
    StaticSemaphore_t buffer;
    SemaphoreHandle_t wake;
    uint32_t order; /* ready publication order, not physical slot index */
    bool wake_pending;
#ifdef WILL_FLOW_TRACE
    uint32_t trace_id;
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    /* Owner-only shadow. It is installed by the RV32 port switch hook,
     * never by a network callback while another task can execute. */
    will_pma_range_model_t grants;
    struct fault_slot *leader; /* compatibility OFF mode */
    struct fault_pending *pending;
    uint64_t join_deadline; /* FIFO waiter deadline, independent of operation */
    bool denied;
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    will_vmem_fault_timing_t timing;
    bool timing_active,timing_notified,timing_scheduled,timing_restored;
#endif
#ifdef WILL_FLOW_TRACE
    bool trace_wake_pending,trace_notified,trace_selected;
#endif
#endif
} fault_slot_t;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
enum { SLOT_COUNT = 2 };
static will_vmem_multi_stats_t stats;
typedef struct fault_pending {
    bool active;
    will_page_id_t page;
    will_mem_ref_t ref;
    uintptr_t fault;
    uint64_t deadline,hard_until;
#ifdef WILL_FLOW_TRACE
    uint32_t trace_id;
#endif
} fault_pending_t;
/* FIFO owner operations survive a timed-out or recycled worker slot.
 * At most two independent page acquisitions; no extra page buffers. */
static fault_pending_t pending[SLOT_COUNT];
/* The page pool may be allocated in PSRAM. Scheduler and cache-off hooks
 * may only inspect this internal grant-authority bitmap, which is set
 * by a validated owner operation and cleared before any owner revoke. */
static uint32_t authorized[8];
#else
enum { SLOT_COUNT = 1 };
#endif
static fault_slot_t slots[SLOT_COUNT];
static will_wdsm_memory_t *memory;
static TaskHandle_t service;
static bool fault_fifo;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
static bool fault_early_wake;
#endif
static uint32_t fault_order;

/* A worker publishes its ready ticket and phase as one short single-core
 * action. No FreeRTOS/net/allocator call occurs with interrupts disabled. */
static void publish_ready(fault_slot_t *s,unsigned phase){
    if(fault_fifo){
        unsigned irq;
        asm volatile("csrrci %0, mstatus, 8":"=r"(irq)::"memory");
        s->order=++fault_order;
        s->phase=phase;
        if(irq&8u)asm volatile("csrsi mstatus, 8":::"memory");
    }else s->phase=phase;
}
static void mark_notification(fault_slot_t *s,bool early){
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    if(s->timing_active && s->phase==RETRY){
        s->timing.notify_us=(uint32_t)esp_timer_get_time();s->timing_notified=true;
    }
#endif
#ifdef WILL_FLOW_TRACE
    if(s->trace_wake_pending && s->phase==RETRY){
        s->trace_notified=true;WFT_EVENT(WFT_FAULT_NOTIFY,0,0,early,s->trace_id,s->page,0);
    }
#endif
#endif
    (void)s;(void)early;
}
static void notify_ready(fault_slot_t *s){
    if(!fault_fifo){mark_notification(s,false);xSemaphoreGive(s->wake);return;}
    if(s->wake_pending)abort();
    s->wake_pending=true;
    /* May be called from the WCP receive callback before ownership_poll.
     * Request an immediate service turn; no artificial aggregation delay. */
    ownership_wake(memory);
}
bool will_fault_fifo_set(will_wdsm_memory_t *m,bool enabled){
    if(memory!=m)return !will_mem_faultable(m);
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(!enabled && fault_early_wake)return false;
#endif
    unsigned irq;
    asm volatile("csrrci %0, mstatus, 8":"=r"(irq)::"memory");
    bool idle=true;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        if(slots[i].phase!=IDLE || slots[i].wake_pending)idle=false;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        if(pending[i].active)idle=false;
#endif
    }
    if(idle)fault_fifo=enabled;
    if(irq&8u)asm volatile("csrsi mstatus, 8":::"memory");
    return idle;
}

static fault_slot_t *IRAM_ATTR find_worker(TaskHandle_t task) {
    for (unsigned i=0;i<SLOT_COUNT;++i)
        if (slots[i].phase!=IDLE && slots[i].worker==task)
            return &slots[i];
    return NULL;
}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
/* portasm.S's external vTaskSwitchContext call is linked through this
 * wrapper, with interrupts off. The old task cannot execute any further
 * application instruction until the selected task's grants are installed.
 * If the SDK/processor differs, the feature cannot be selected. */
_Static_assert(configNUMBER_OF_CORES==1,"PMA grant switch requires single core");
extern void __real_vTaskSwitchContext(void);
/* SDK portasm.S reads this exact exported TCB array. On this SDK the
 * public xTaskGetCurrentTaskHandle lives in flash, so the scheduler hook
 * must use the same DRAM symbol as the port, not call flash with cache off. */
extern TaskHandle_t volatile pxCurrentTCBs[configNUMBER_OF_CORES];
void IRAM_ATTR __wrap_vTaskSwitchContext(void) {
    __real_vTaskSwitchContext();
    if (!memory) return;
    fault_slot_t *s=find_worker(pxCurrentTCBs[0]);
    const will_pma_range_model_t *g=NULL;
    if(s && s->range && (s->phase==RUNNING || s->phase==RETRY))
        g=&s->grants;
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    bool timing_select=s && s->phase==RETRY && s->timing_active && s->timing_notified && !s->timing_scheduled;
    if(timing_select){s->timing_scheduled=true;s->timing.scheduled_us=(uint32_t)esp_timer_get_time();}
#endif
#ifdef WILL_FLOW_TRACE
    bool traced=s && s->phase==RETRY && s->trace_wake_pending && s->trace_notified && !s->trace_selected;
    if(traced){s->trace_selected=true;WFT_FAULT(WFT_FAULT_SCHEDULE,0,0,0,s->trace_id,s->page,0);}
#endif
    ++stats.switches;
    bool changed=false;
    if(!will_pair_guard_switch_scope(g,authorized,&changed))abort();
    if(changed)++stats.grant_switches;
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    if(timing_select)s->timing.pma_us=(uint32_t)esp_timer_get_time();
#endif
#ifdef WILL_FLOW_TRACE
    if(traced)WFT_FAULT(WFT_FAULT_PMA_RESTORE,0,0,changed,s->trace_id,s->page,0);
#endif
}
/* Owner revoke, including quarantine/freeze, removes every shadow grant
 * before the page is invalidated or a later publication can reuse it.
 * will_mm calls this only from the single owner on mode6. */
void will_fault_revoke_grants(unsigned page){
    if(page>=256)abort();
    authorized[page/32u]&=~(UINT32_C(1)<<(page%32u));
    for(unsigned i=0;i<SLOT_COUNT;++i)will_pma_span_revoke(&slots[i].grants,page);
}
bool will_vmem_multi_stats(will_vmem_multi_stats_t *out){
    if(!out)return false;
    unsigned irq;
    asm volatile("csrrci %0, mstatus, 8":"=r"(irq)::"memory");
    *out=stats;
    if(irq&8u)asm volatile("csrsi mstatus, 8":::"memory");
    return true;
}
#endif
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "fault state must be lock free");
#ifdef CONFIG_WILL_CODE_FAULT
/* Keep the existing cross-component exception-wrapper dependency without
 * introducing a component build cycle. These are declared in fault.h. */
extern bool will_wcode_scope_idle(void);
extern bool will_wcode_data_fault_allowed_here(void);
bool will_data_scope_accepts_code_here(void) {
    TaskHandle_t task=xTaskGetCurrentTaskHandle();
    /* A code scope still has one global execution/pin set. Permit only
     * the original data→code nesting, with no other active data scope. */
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        unsigned p=s->phase;
        if(p!=IDLE && (p!=RUNNING || s->worker!=task))return false;
    }
    return true;
}
#endif

void will_fault_start(will_wdsm_memory_t *m) {
    if(memory==m)return;
    if(memory)abort();
    service=xTaskGetCurrentTaskHandle();
    fault_fifo=will_mem_peer_fault_fifo_enabled(m);fault_order=0;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    memset(authorized,0,sizeof authorized);
    memset(pending,0,sizeof pending);
#endif
    for(unsigned i=0;i<SLOT_COUNT;++i){
        slots[i].wake_pending=false;
        slots[i].wake=xSemaphoreCreateBinaryStatic(&slots[i].buffer);
        if(!slots[i].wake)abort();
    }
    memory=m;
}

void will_fault_stop(will_wdsm_memory_t *m) {
    if(memory!=m)return;
    /* Workers must be joined before runtime destroy. */
    for(unsigned i=0;i<SLOT_COUNT;++i){
        if(slots[i].phase!=IDLE || slots[i].wake_pending)abort();
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        if(pending[i].active)abort();
#endif
    }
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(fault_early_wake){(void)will_wcp_set_rx_ready_hook(m->net,NULL,NULL,NULL);fault_early_wake=false;}
#endif
    memory=NULL;
    for(unsigned i=0;i<SLOT_COUNT;++i)vSemaphoreDelete(slots[i].wake);
}

bool will_fault_pinned(will_wdsm_memory_t *m,unsigned page){
    if(memory!=m)return false;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        if(s->phase<RUNNING)continue;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(s->range){
            if(page<256 && s->generation[page])return true;
            continue;
        }
#endif
        if(page==s->page)return true;
    }
    return false;
}

static void complete_one(fault_slot_t *s,will_status_t status,will_page_id_t page){
    (void)page;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(s->range && s->phase!=CHECK && s->phase!=IN_FLIGHT)abort();
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(status==WILL_OK && s->phase==IN_FLIGHT && s->range){
        if(page!=s->page || page>=256 || !s->generation[page] ||
           s->generation[page]!=s->fault_ref.generation ||
           !will_pma_span_grant(&s->grants,page))status=WILL_ERR_IO;
        else authorized[page/32u]|=UINT32_C(1)<<(page%32u);
    }
    s->leader=NULL;s->pending=NULL;s->join_deadline=0;
#endif
#ifdef WILL_FLOW_TRACE
    if(s->phase==IN_FLIGHT)WFT_EVENT(WFT_FAULT_READY,0,0,0,s->trace_id,s->page,status);
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    if(s->phase==IN_FLIGHT && status==WILL_OK){
        s->timing.ready_us=(uint32_t)esp_timer_get_time();s->timing_active=true;
    }
#endif
#ifdef WILL_FLOW_TRACE
    if(s->phase==IN_FLIGHT && status==WILL_OK)s->trace_wake_pending=true;
#endif
#endif
    s->result=status;
    s->phase=status!=WILL_OK?FAILED:s->phase==CHECK?RUNNING:RETRY;
    notify_ready(s);
}
static void complete(will_status_t status,will_page_id_t page,void *ctx){
    fault_slot_t *s=ctx;
    if(!s)abort();
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    /* Resolve this generation's single acquisition once. Capture the
     * complete group before giving any worker a semaphore (preemption
     * may run it to scope exit immediately). No follower can join an
     * already completed owner operation. */
    fault_slot_t *done[SLOT_COUNT];unsigned n=0;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *f=&slots[i];
        if(f->phase==IN_FLIGHT && f->leader==s)done[n++]=f;
    }
    if(!n){if(s->phase!=CHECK)abort();complete_one(s,status,page);return;}
    for(unsigned i=0;i<n;++i){
        fault_slot_t *f=done[i];
        if(f->fault_ref.address!=s->fault_ref.address ||
           f->fault_ref.generation!=s->fault_ref.generation)abort();
        if(status==WILL_OK &&
           (page!=f->page || page>=256 || !f->generation[page] ||
            f->generation[page]!=f->fault_ref.generation ||
            !will_pma_span_grant(&f->grants,page)))f->result=WILL_ERR_IO;
        else {f->result=status;if(status==WILL_OK)authorized[page/32u]|=UINT32_C(1)<<(page%32u);}
#ifdef WILL_FLOW_TRACE
        WFT_EVENT(WFT_FAULT_READY,0,0,0,f->trace_id,f->page,f->result);
#endif
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
        if(f->result==WILL_OK){f->timing.ready_us=(uint32_t)esp_timer_get_time();f->timing_active=true;}
#endif
#ifdef WILL_FLOW_TRACE
        if(f->result==WILL_OK)f->trace_wake_pending=true;
#endif
        f->leader=NULL;f->pending=NULL;f->join_deadline=0;
        f->phase=f->result==WILL_OK?RETRY:FAILED;
    }
    for(unsigned i=0;i<n;++i)notify_ready(done[i]);
#else
    complete_one(s,status,page);
#endif
}
bool will_fault_ready(const will_wdsm_memory_t *m){
    if(memory!=m)return false;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        unsigned p=slots[i].phase;
        if(p==CHECK || p==REQUEST || p==END_SCOPE || slots[i].wake_pending)return true;
    }
    return false;
}
uint64_t will_fault_deadline(const will_wdsm_memory_t *m){
    uint64_t due=UINT64_MAX;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(memory==m && fault_fifo)for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        if(s->phase==IN_FLIGHT && s->pending && s->join_deadline<due)
            due=s->join_deadline;
    }
#else
    (void)m;
#endif
    return due;
}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
static uint64_t fault_after(uint64_t now,uint16_t timeout){
    return UINT64_MAX-now<timeout?UINT64_MAX:now+timeout;
}
static bool same_fault(will_mem_ref_t a,will_mem_ref_t b){
    return a.address==b.address && a.generation==b.generation;
}
static void attach_pending(fault_slot_t *s,fault_pending_t *op,uint64_t now,bool joined){
    s->pending=op;
    s->join_deadline=fault_after(now,s->timeout);
    s->phase=IN_FLIGHT;
    if(joined){
        ++stats.coalesced;
#ifdef WILL_FLOW_TRACE
        WFT_EVENT(WFT_FAULT_JOIN,0,0,0,s->trace_id,s->page,op->trace_id);
#endif
    }
}
static void complete_pending(will_status_t status,will_page_id_t page,void *ctx){
    fault_pending_t *op=ctx;
    if(!op || !op->active)abort();
    uint64_t now=memory_now(memory);
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        if(s->phase!=IN_FLIGHT || s->pending!=op)continue;
        if(!same_fault(s->fault_ref,op->ref))abort();
        /* A completed exchange may populate the local cache after this
         * waiter expired. It cannot grant that expired scope. */
        will_status_t result=will_fault_fifo_waiter_live(now,s->join_deadline)?status:WILL_ERR_TIMEOUT;
        if(result==WILL_ERR_TIMEOUT && status==WILL_OK)++stats.fifo_waiter_timeouts;
        complete_one(s,result,page);
    }
    /* No callback can target a reused slot. Until this point acquisition
     * identity remained alive even if every worker left its scope. */
    *op=(fault_pending_t){0};
}
static void submit_pending(will_wdsm_memory_t *m,fault_slot_t *s,will_mem_ref_t ref){
    fault_pending_t *op=NULL;
    uint64_t now=memory_now(m),deadline=fault_after(now,s->timeout);
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_pending_t *f=&pending[i];
        if(!f->active){if(!op)op=f;continue;}
        if(!same_fault(f->ref,ref))continue;
        /* Only extend the exact still-live owner acquisition. Do not
         * revive a timed-out transport or manufacture a new custody request. */
        if(now>=f->deadline){
            s->phase=IN_FLIGHT;complete_one(s,WILL_ERR_BUSY,s->page);return;
        }
        /* Bound TOTAL callback lifetime by the original core maximum,
         * not an unbounded chain of later joiners. If extending the same
         * local callback is no longer possible, share its actual terminal
         * result; no extra ACQUIRE is issued to satisfy a late waiter. */
        uint64_t capped=will_fault_fifo_bound(deadline,f->hard_until);
        if(capped>f->deadline && will_guard_fault_extend(m,ref,complete_pending,f,capped))
            f->deadline=capped;
        attach_pending(s,f,now,true);
        return;
    }
    if(!op){s->phase=IN_FLIGHT;complete_one(s,WILL_ERR_BUSY,s->page);return;}
    uint16_t longest=s->timeout;
    *op=(fault_pending_t){.active=true,.page=s->page,.ref=ref,
        .fault=(uintptr_t)s->saved.mtval,.deadline=deadline,
        .hard_until=fault_after(now,UINT16_MAX)
#ifdef WILL_FLOW_TRACE
        ,.trace_id=s->trace_id
#endif
    };
    attach_pending(s,op,now,false);
    /* Already published followers share one request. Use the longest
     * timeout for the underlying custody operation, never for a waiter. */
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *f=&slots[i];
        if(f==s || f->phase!=REQUEST || !same_fault(f->fault_ref,ref))continue;
        attach_pending(f,op,now,true);
        if(f->timeout>longest)longest=f->timeout;
    }
    op->deadline=fault_after(now,longest);
    ++stats.acquisitions;
#ifdef WILL_FLOW_TRACE
    WFT_EVENT(WFT_FAULT_DISPATCH,0,0,0,s->trace_id,s->page,ref.generation);
#endif
    will_status_t status=will_vmem_resolve(m,ref,op->fault,longest,complete_pending,op);
    if(status!=WILL_OK)complete_pending(status,s->page,op);
}
#endif
static void poll_one(will_wdsm_memory_t *m,fault_slot_t *s) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(s->phase==END_SCOPE){
        if(!s->range)abort();
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        /* Service task runs with broad deny, not another worker's model. */
        s->grants=(will_pma_range_model_t){0};
#else
        if(!will_guard_end_scope(m))abort(); /* never return with residual grants */
#endif
        s->phase=FAILED;
        notify_ready(s);
        return;
    }
    if(s->phase==CHECK && s->range){
        will_gaddr_t base;
        will_status_t rc=WILL_ERR_INVALID;
        if(will_gaddr_page_base(m->directory,0,&base)){
            s->range_base=(uintptr_t)base;
            memset(s->generation,0,sizeof s->generation);
            rc=WILL_OK;
            will_page_id_t local_pages[3];
            unsigned local_count=0;
            for(unsigned i=0;i<s->count && rc==WILL_OK;++i){
                will_page_id_t page; uint32_t bytes;
                bool local_eligible;
                will_mem_ref_t ref=s->ordered[i];
                rc=will_guard_scope_validate(m,ref,&page,&bytes,&local_eligible);
                if(rc!=WILL_OK)break;
                if(page>=256 || s->generation[page] ||
                   ref.address!=base+(will_gaddr_t)page*4096u){
                    rc=WILL_ERR_INVALID; break;
                }
                s->generation[page]=ref.generation;
                if(i==0)s->bytes=bytes;
                if(local_eligible && local_count<3)local_pages[local_count++]=page;
            }
            /* Only after every ref was validated can the parked worker's
             * first local pages receive grants. Remote refs remain denied. */
            if(rc==WILL_OK){
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
                for(unsigned i=0;i<local_count;++i){
                    if(!will_pma_span_grant(&s->grants,local_pages[i])){rc=WILL_ERR_IO;break;}
                    will_guard_scope_mark_dirty(m,local_pages[i]);
                    authorized[local_pages[i]/32u]|=UINT32_C(1)<<(local_pages[i]%32u);
                }
#else
                if(!will_guard_scope_pregrant(m,local_pages,local_count))rc=WILL_ERR_IO;
#endif
            }
        }
        complete(rc,0,s);
        return;
    }
#endif
    if (s->phase == CHECK) {
        uint32_t offset;
        will_page_entry_t entry;
        will_status_t status = WILL_ERR_INVALID;
        if (will_gaddr_locate(m->directory, s->ref.address, &s->page,
                              &offset) &&
            !offset) {
            status = will_gaddr_query(m->directory, s->page, &entry);
            if (status == WILL_OK) {
                if (entry.generation != s->ref.generation || !entry.bytes)
                    status = WILL_ERR_STALE;
                else if (entry.state != WILL_PAGE_OWNED ||
                         ownership_pinned(m, s->page))
                    status = WILL_ERR_BUSY;
                else
                    s->bytes = entry.bytes;
            }
        }
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
        if(status==WILL_OK &&
           will_mem_peer_guarded_pointer(m,s->ref)!=(void*)(uintptr_t)s->ref.address)
            status=WILL_ERR_UNSUPPORTED;
        if(status==WILL_OK)(void)will_pair_preflight_local(m,s->ref);
#endif
        complete(status, s->page, s);
    } else if (s->phase == REQUEST) {
        will_mem_ref_t ref=s->ref;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(s->range)ref=s->fault_ref;
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        if(fault_fifo){submit_pending(m,s,ref);return;}
        /* Same page+generation joins an already committed owner request.
         * Do not lengthen a later shorter-timeout operation. */
        for(unsigned i=0;i<SLOT_COUNT;++i){
            fault_slot_t *f=&slots[i];
            if(f==s || f->phase!=IN_FLIGHT || f->leader!=f ||
               f->fault_ref.address!=ref.address ||
               f->fault_ref.generation!=ref.generation)continue;
            if(!will_fault_joinable(f->timeout,s->timeout)){
                s->phase=IN_FLIGHT;s->leader=s;
                complete(WILL_ERR_BUSY,s->page,s);return;
            }
            s->leader=f;s->phase=IN_FLIGHT;++stats.coalesced;
#ifdef WILL_FLOW_TRACE
            WFT_EVENT(WFT_FAULT_JOIN,0,0,0,s->trace_id,s->page,f->trace_id);
#endif
            return;
        }
        s->leader=s;
#endif
        s->phase=IN_FLIGHT;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        /* REQUEST peers have not yet submitted any owner operation. Join
         * compatible ones before the leader can complete synchronously. */
        for(unsigned i=0;i<SLOT_COUNT;++i){
            fault_slot_t *f=&slots[i];
            if(f==s || f->phase!=REQUEST ||
               f->fault_ref.address!=ref.address ||
               f->fault_ref.generation!=ref.generation ||
               !will_fault_joinable(s->timeout,f->timeout))continue;
            f->leader=s;f->phase=IN_FLIGHT;++stats.coalesced;
#ifdef WILL_FLOW_TRACE
            WFT_EVENT(WFT_FAULT_JOIN,0,0,0,f->trace_id,f->page,s->trace_id);
#endif
        }
        ++stats.acquisitions;
#endif
#ifdef WILL_FLOW_TRACE
        WFT_EVENT(WFT_FAULT_DISPATCH,0,0,0,s->trace_id,s->page,ref.generation);
#endif
        will_status_t status = will_vmem_resolve(m, ref, s->saved.mtval,
                                                 s->timeout, complete, s);
        if (status != WILL_OK)
            complete(status, s->page, s);
    }
}

void will_fault_poll(will_wdsm_memory_t *m){
    if(memory!=m)return;
    if(!fault_fifo){
        for(unsigned i=0;i<SLOT_COUNT;++i)poll_one(m,&slots[i]);
        return;
    }
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    uint64_t now=memory_now(m);
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        if(s->phase==IN_FLIGHT && s->pending && !will_fault_fifo_waiter_live(now,s->join_deadline)){
            ++stats.fifo_waiter_timeouts;
            complete_one(s,WILL_ERR_TIMEOUT,s->page);
        }
    }
#endif
    /* Snapshot ready orders, then consume at most SLOT_COUNT actions per
     * service turn. Worker publication order is independent of slot reuse;
     * revalidate if a completion or coalescing already consumed a slot. */
    uint32_t orders[SLOT_COUNT];unsigned ready=0,irq;
    asm volatile("csrrci %0, mstatus, 8":"=r"(irq)::"memory");
    for(unsigned i=0;i<SLOT_COUNT;++i){
        unsigned p=slots[i].phase;
        orders[i]=slots[i].order;
        if(p==CHECK || p==REQUEST || p==END_SCOPE)ready|=1u<<i;
    }
    if(irq&8u)asm volatile("csrsi mstatus, 8":::"memory");
    while(ready){
        int i=will_fault_fifo_pick(orders,ready,SLOT_COUNT,true);
        if(i<0)abort();
        unsigned first=(unsigned)__builtin_ctz(ready);
        ready&=~(1u<<(unsigned)i);
        fault_slot_t *s=&slots[i];
        unsigned p=s->phase;
        if(s->order!=orders[i] || (p!=CHECK && p!=REQUEST && p!=END_SCOPE))continue;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        ++stats.fifo_selected;
        if((unsigned)i!=first)++stats.fifo_reordered;
#else
        (void)first;
#endif
        poll_one(m,s);
    }
}
static void flush_ready(will_wdsm_memory_t *m,bool early){
    if(memory!=m || !fault_fifo)return;
    uint32_t orders[SLOT_COUNT];unsigned ready=0;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        orders[i]=slots[i].order;
        if(slots[i].wake_pending && (!early || slots[i].phase==RETRY || slots[i].phase==FAILED))ready|=1u<<i;
    }
    if(!ready)return;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(ready&(ready-1))++stats.fifo_batches;
    if(early)++stats.early_wake_batches;
#endif
    /* End of one memory owner service turn: admit every ready worker to
     * the RTOS together, after the transport/business/maintenance state
     * has been advanced. No high-priority early waiter can preempt the
     * owner midway through publishing a coalesced completion group. */
    vTaskSuspendAll();
    while(ready){
        int i=will_fault_fifo_pick(orders,ready,SLOT_COUNT,true);
        if(i<0)abort();
        ready&=~(1u<<(unsigned)i);
        slots[i].wake_pending=false;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        if(early)++stats.early_wake_workers;
#endif
        mark_notification(&slots[i],early);
        xSemaphoreGive(slots[i].wake);
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        ++stats.fifo_notifications;
#endif
    }
    (void)xTaskResumeAll();
}
void will_fault_flush(will_wdsm_memory_t *m){flush_ready(m,false);}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
static bool early_pending(void *ctx){
    if(memory!=ctx || !fault_fifo || !fault_early_wake)return false;
    for(unsigned i=0;i<SLOT_COUNT;++i)
        if(slots[i].wake_pending && (slots[i].phase==RETRY || slots[i].phase==FAILED))return true;
    return false;
}
static void early_notify(void *ctx){flush_ready(ctx,true);}
bool will_mem_peer_fault_early_wake(will_wdsm_memory_t *m,bool enabled){
    if(!m || memory!=m || service!=xTaskGetCurrentTaskHandle())return false;
    if(fault_early_wake==enabled)return true;
    if(enabled && !fault_fifo)return false;
    if(!will_fault_fifo_set(m,true))return false;
    if(!will_wcp_set_rx_ready_hook(m->net,enabled?early_pending:NULL,enabled?early_notify:NULL,enabled?m:NULL))return false;
    fault_early_wake=enabled;return true;
}
bool will_mem_peer_fault_early_wake_enabled(const will_wdsm_memory_t *m){return m && memory==m && fault_early_wake;}
bool will_vmem_last_fault_timing(will_vmem_fault_timing_t *out){
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    fault_slot_t *s=find_worker(xTaskGetCurrentTaskHandle());
    if(!out || !s || !s->timing_restored)return false;
    *out=s->timing;return true;
#else
    (void)out;return false;
#endif
}
#endif
static void wait_result(fault_slot_t *s) {
    ownership_wake(memory);
    while (xSemaphoreTake(s->wake, portMAX_DELAY) != pdTRUE) {
    }
}
static will_status_t run_begin(will_wdsm_memory_t *m,uint16_t timeout,
                               fault_slot_t **out){
    unsigned idle=IDLE;
    if(!m || m!=memory || !timeout || xPortInIsrContext() ||
       !xPortCanYield() || !esp_ptr_internal(&idle) ||
       xTaskGetCurrentTaskHandle()==service ||
       xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING)return WILL_ERR_INVALID;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(!will_guard_range(m) || !stats.switches)return WILL_ERR_UNSUPPORTED;
#endif
    TaskHandle_t task=xTaskGetCurrentTaskHandle();
    if(find_worker(task))return WILL_ERR_BUSY;
    fault_slot_t *s=NULL;
    for(unsigned i=0;i<SLOT_COUNT;++i){
        idle=IDLE;
        if(atomic_compare_exchange_strong(&slots[i].phase,&idle,CLAIMED)){s=&slots[i];break;}
    }
    if(!s)return WILL_ERR_BUSY;
#ifdef CONFIG_WILL_CODE_FAULT
    /* Code scope retains a single owner; reverse or concurrent nesting
     * is rejected. Code claims its own phase before checking these slots. */
    if(!will_wcode_scope_idle()){s->phase=IDLE;return WILL_ERR_BUSY;}
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
    s->timing_active=s->timing_notified=s->timing_scheduled=s->timing_restored=false;
#endif
#ifdef WILL_FLOW_TRACE
    s->trace_wake_pending=s->trace_notified=s->trace_selected=false;
#endif
#endif
    s->worker=task;
    s->timeout=timeout;
#ifdef WILL_FLOW_TRACE
    s->trace_id=0;
#endif
    if(s->wake_pending)abort();
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    s->grants=(will_pma_range_model_t){0};s->leader=NULL;s->pending=NULL;s->join_deadline=0;s->denied=false;
    unsigned used=0;
    for(unsigned i=0;i<SLOT_COUNT;++i)if(slots[i].phase!=IDLE)++used;
    unsigned irq;
    asm volatile("csrrci %0, mstatus, 8":"=r"(irq)::"memory");
    if(used>stats.contexts_peak)stats.contexts_peak=used;
    if(irq&8u)asm volatile("csrsi mstatus, 8":::"memory");
#endif
    *out=s;
    return WILL_OK;
}
static will_status_t run_end(fault_slot_t *s){
    will_status_t result=s->result;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(s->range){
        publish_ready(s,END_SCOPE);
        wait_result(s);
        s->range=false;s->count=0;
    }
#endif
    s->worker=NULL;
    s->phase=IDLE;
    return result;
}
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
bool will_fault_resolution_allowed(const will_wdsm_memory_t *m,will_mem_ref_t ref,uintptr_t fault){
    if(memory!=m)return false;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(fault_fifo)for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_pending_t *op=&pending[i];
        if(op->active && same_fault(ref,op->ref) && fault==op->fault)return true;
    }
#endif
    for(unsigned i=0;i<SLOT_COUNT;++i){
        fault_slot_t *s=&slots[i];
        if(s->range && s->phase==IN_FLIGHT &&
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
           s->leader==s &&
#endif
           ref.address==s->fault_ref.address && ref.generation==s->fault_ref.generation &&
           fault==(uintptr_t)s->saved.mtval)return true;
    }
    return false;
}
will_status_t will_vmem_run_refs(will_wdsm_memory_t *m,const will_mem_ref_t *refs,
    size_t count,uint16_t timeout,will_vmem_refs_body_t body,void *ctx){
    if(!refs || !count || count>256 || !body || !will_guard_range(m))return WILL_ERR_INVALID;
    fault_slot_t *s=NULL;
    will_status_t rc=run_begin(m,timeout,&s);
    if(rc!=WILL_OK)return rc;
    s->range=true;s->count=(unsigned)count;
    memcpy(s->ordered,refs,count*sizeof(*refs));
    s->ref=s->ordered[0];
    publish_ready(s,CHECK);
    wait_result(s);
    if(s->result==WILL_OK && setjmp(s->failure)==0)
        body(s->ordered,count,ctx);
    return run_end(s);
}
#endif
will_status_t will_vmem_run(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            uint16_t timeout, will_vmem_body_t body,
                            void *ctx) {
    if(!body)return WILL_ERR_INVALID;
    fault_slot_t *s=NULL;
    will_status_t rc=run_begin(m,timeout,&s);
    if(rc!=WILL_OK)return rc;
    s->ref=ref;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    s->range=will_guard_range(m);
    if(s->range){s->count=1;s->ordered[0]=ref;}
#endif
    publish_ready(s,CHECK);
    wait_result(s);
    if (s->result == WILL_OK)
        if (setjmp(s->failure) == 0)
            body((void *)(uintptr_t)ref.address, s->bytes, ctx);
    return run_end(s);
}

void __attribute__((used, noinline)) will_fault_wait(void) {
    fault_slot_t *s=find_worker(xTaskGetCurrentTaskHandle());
    if(!s || s->phase!=TRAPPED)abort();
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
    if(s->denied){
        s->result=WILL_ERR_REJECTED;s->phase=FAILED;
#ifdef WILL_FLOW_TRACE
        WFT_EVENT(WFT_FAULT_READY,0,0,0,s->trace_id,s->page,WILL_ERR_REJECTED);
#endif
    }
    else
#endif
    {
#ifdef WILL_FLOW_TRACE
        uint32_t gen=s->ref.generation;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(s->range)gen=s->fault_ref.generation;
#endif
        WFT_EVENT(WFT_FAULT_QUEUE,0,0,0,s->trace_id,s->page,gen);
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
        s->timing_active=s->timing_notified=s->timing_scheduled=s->timing_restored=false;
#endif
#ifdef WILL_FLOW_TRACE
        s->trace_wake_pending=s->trace_notified=s->trace_selected=false;
#endif
#endif
        publish_ready(s,REQUEST);wait_result(s);
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#ifdef WILL_FLOW_TRACE
        if(s->trace_wake_pending)WFT_EVENT(WFT_FAULT_WORKER,0,0,0,s->trace_id,s->page,s->result);
#endif
#endif
    }
    if (s->result != WILL_OK) {
#ifdef CONFIG_WILL_CODE_FAULT
        extern void will_code_abandon_nested(void);
        will_code_abandon_nested();
#endif
        longjmp(s->failure, 1);
    }
}

/* The call restores sp before ecall. IDF restores the original GPRs and
 * mepc from the replacement frame on this second trap. */
extern char will_fault_return[];
static void IRAM_ATTR __attribute__((naked)) trampoline(void) {
    asm volatile("call will_fault_wait\n"
                 ".global will_fault_return\n"
                 "will_fault_return: ecall\n"
                 "unimp\n");
}
extern void __real_xt_unhandled_exception(void *);
#ifdef CONFIG_WILL_CODE_FAULT
void IRAM_ATTR will_data_exception(void *ptr) {
#else
void IRAM_ATTR __wrap_xt_unhandled_exception(void *ptr) {
#endif
    RvExcFrame *f = ptr;
    fault_slot_t *s=find_worker(xTaskGetCurrentTaskHandle());
    unsigned phase = s?s->phase:IDLE;
    if ((phase == RUNNING || phase == RETRY) && (f->mstatus & (1u << 7)) &&
        !xPortInIsrContext() && xTaskGetCurrentTaskHandle() == s->worker) {
        bool inside=(uintptr_t)f->mtval-(uintptr_t)s->ref.address < s->bytes;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(s->range && phase==RUNNING && (f->mcause==5 || f->mcause==7)){
            uintptr_t offset=(uintptr_t)f->mtval-s->range_base;
            unsigned page=(unsigned)(offset/4096u);
            inside=offset<256u*4096u && s->generation[page]!=0;
            if(inside){
                s->page=(will_page_id_t)page;
                s->fault_ref=(will_mem_ref_t){s->range_base+(uintptr_t)page*4096u,s->generation[page]};
            }
        }
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
        /* A controlled worker's attempt to touch somebody else's guarded
         * page must fail closed without installing a permission or asking
         * the network for the undeclared address. Other exceptions retain
         * the SDK panic path. */
        bool guarded_fault=s->range &&
            (uintptr_t)f->mtval-s->range_base<256u*4096u;
#endif
        if (phase == RUNNING && (f->mcause == 5 || f->mcause == 7) && (inside
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
            || guarded_fault
#endif
            )
#ifdef CONFIG_WILL_CODE_FAULT
            && will_wcode_data_fault_allowed_here()
#endif
        ) {
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
            if(f->mcause==5)++loads;else ++stores;last_pc=f->mepc;
#endif
            s->saved = *f;
#ifdef WILL_FLOW_TRACE
            uint32_t gen=s->ref.generation;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
            if(s->range && inside)gen=s->fault_ref.generation;
#endif
            s->trace_id=will_ft_next_fault();
            WFT_FAULT(WFT_FAULT_ENTER,(uint8_t)f->mcause,0,inside?1:0,
                      s->trace_id,(uint32_t)s->page,gen);
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
            ++stats.faults;s->denied=!inside;
            if(s->denied)++stats.denied;
#endif
            s->phase = TRAPPED;
            f->mepc = (long)trampoline;
            return;
        }
        if (phase == RETRY && f->mcause == 11 &&
            f->mepc == (long)will_fault_return && f->sp == s->saved.sp) {
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
            ++restores;
#endif
            *f = s->saved;
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
#if defined(CONFIG_ESP_TIMER_IN_IRAM) && defined(CONFIG_WILL_TEST_DUAL_GUARD)
            if(s->timing_active && s->timing_scheduled){
                s->timing.resume_us=(uint32_t)esp_timer_get_time();s->timing_restored=true;
            }
#endif
#ifdef WILL_FLOW_TRACE
            s->trace_wake_pending=false;
#endif
#endif
#ifdef WILL_FLOW_TRACE
            WFT_FAULT(WFT_FAULT_RESUME,11,0,0,s->trace_id,s->page,0);
#endif
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
            ++stats.restores;
#endif
            s->phase = RUNNING;
            return;
        }
    }
    __real_xt_unhandled_exception(ptr);
}
