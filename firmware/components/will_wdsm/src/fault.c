#include "esp_attr.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "memory_internal.h"
#include "willos/net/wcp_espnow.h"
#include "riscv/rvruntime-frames.h"
#include <setjmp.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

/* Single core, one registered application task. The exception vector only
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
static struct {
    _Atomic unsigned phase;
    TaskHandle_t worker, service;
    will_wdsm_memory_t *memory;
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
} slot;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "fault state must be lock free");
#ifdef CONFIG_WILL_CODE_FAULT
/* Keep the existing cross-component exception-wrapper dependency without
 * introducing a component build cycle. These are declared in fault.h. */
extern bool will_wcode_scope_idle(void);
extern bool will_wcode_data_fault_allowed_here(void);
bool will_data_scope_accepts_code_here(void) {
    unsigned phase=slot.phase;
    return phase==IDLE || (phase==RUNNING && slot.worker==xTaskGetCurrentTaskHandle());
}
#endif

void will_fault_start(will_wdsm_memory_t *m) {
    if(slot.memory==m)return;
    if(slot.memory)abort();
    slot.memory = m;
    slot.service = xTaskGetCurrentTaskHandle();
    slot.wake = xSemaphoreCreateBinaryStatic(&slot.buffer);
}

void will_fault_stop(will_wdsm_memory_t *m) {
    if (slot.memory != m)
        return;
    /* Workers must be joined before the runtime is destroyed. */
    if (slot.phase != IDLE)
        abort();
    vSemaphoreDelete(slot.wake);
    slot.memory = NULL;
}

bool will_fault_pinned(will_wdsm_memory_t *m, unsigned page) {
    if(slot.memory!=m || slot.phase<RUNNING)return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(slot.range)return page<256 && slot.generation[page]!=0;
#endif
    return page==slot.page;
}

static void complete(will_status_t status, will_page_id_t page, void *ctx) {
    (void)page;
    (void)ctx;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(slot.range && slot.phase!=CHECK && slot.phase!=IN_FLIGHT)abort();
#endif
    slot.result = status;
    slot.phase = status != WILL_OK     ? FAILED
                 : slot.phase == CHECK ? RUNNING
                                       : RETRY;
    xSemaphoreGive(slot.wake);
}
bool will_fault_ready(const will_wdsm_memory_t *m) {
    unsigned phase = slot.phase;
    return slot.memory == m && (phase == CHECK || phase == REQUEST || phase == END_SCOPE);
}

void will_fault_poll(will_wdsm_memory_t *m) {
    if (slot.memory != m)
        return;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(slot.phase==END_SCOPE){
        if(!slot.range || !will_guard_end_scope(m))abort(); /* never return with residual grants */
        slot.phase=FAILED;
        xSemaphoreGive(slot.wake);
        return;
    }
    if(slot.phase==CHECK && slot.range){
        will_gaddr_t base;
        will_status_t rc=WILL_ERR_INVALID;
        if(will_gaddr_page_base(m->directory,0,&base)){
            slot.range_base=(uintptr_t)base;
            memset(slot.generation,0,sizeof slot.generation);
            rc=WILL_OK;
            will_page_id_t local_pages[3];
            unsigned local_count=0;
            for(unsigned i=0;i<slot.count && rc==WILL_OK;++i){
                will_page_id_t page; uint32_t bytes;
                bool local_eligible;
                will_mem_ref_t ref=slot.ordered[i];
                rc=will_guard_scope_validate(m,ref,&page,&bytes,&local_eligible);
                if(rc!=WILL_OK)break;
                if(page>=256 || slot.generation[page] ||
                   ref.address!=base+(will_gaddr_t)page*4096u){
                    rc=WILL_ERR_INVALID; break;
                }
                slot.generation[page]=ref.generation;
                if(i==0)slot.bytes=bytes;
                if(local_eligible && local_count<3)local_pages[local_count++]=page;
            }
            /* Only after every ref was validated can the parked worker's
             * first local pages receive grants. Remote refs remain denied. */
            if(rc==WILL_OK && !will_guard_scope_pregrant(m,local_pages,local_count))
                rc=WILL_ERR_IO;
        }
        complete(rc,0,NULL);
        return;
    }
#endif
    if (slot.phase == CHECK) {
        uint32_t offset;
        will_page_entry_t entry;
        will_status_t status = WILL_ERR_INVALID;
        if (will_gaddr_locate(m->directory, slot.ref.address, &slot.page,
                              &offset) &&
            !offset) {
            status = will_gaddr_query(m->directory, slot.page, &entry);
            if (status == WILL_OK) {
                if (entry.generation != slot.ref.generation || !entry.bytes)
                    status = WILL_ERR_STALE;
                else if (entry.state != WILL_PAGE_OWNED ||
                         ownership_pinned(m, slot.page))
                    status = WILL_ERR_BUSY;
                else
                    slot.bytes = entry.bytes;
            }
        }
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
        if(status==WILL_OK &&
           will_mem_peer_guarded_pointer(m,slot.ref)!=(void*)(uintptr_t)slot.ref.address)
            status=WILL_ERR_UNSUPPORTED;
        if(status==WILL_OK)(void)will_pair_preflight_local(m,slot.ref);
#endif
        complete(status, slot.page, NULL);
    } else if (slot.phase == REQUEST) {
        slot.phase = IN_FLIGHT;
        will_mem_ref_t ref=slot.ref;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(slot.range)ref=slot.fault_ref;
#endif
        will_status_t status = will_vmem_resolve(m, ref, slot.saved.mtval,
                                                 slot.timeout, complete, NULL);
        if (status != WILL_OK)
            complete(status, slot.page, NULL);
    }
}

static void wait_result(void) {
    ownership_wake(slot.memory);
    while (xSemaphoreTake(slot.wake, portMAX_DELAY) != pdTRUE) {
    }
}
static will_status_t run_begin(will_wdsm_memory_t *m,uint16_t timeout){
    unsigned idle = IDLE;
    if (!m || m != slot.memory || !timeout || xPortInIsrContext() ||
        !xPortCanYield() || !esp_ptr_internal(&idle) ||
        xTaskGetCurrentTaskHandle() == slot.service ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
        return WILL_ERR_INVALID;
    if (!atomic_compare_exchange_strong(&slot.phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
#ifdef CONFIG_WILL_CODE_FAULT
    /* The code scope claims its own state before checking this slot. Check
     * after our claim as well, so preemption cannot grant both independent
     * scopes or reverse their only supported nesting order. */
    if (!will_wcode_scope_idle()) {
        slot.phase=IDLE;
        return WILL_ERR_BUSY;
    }
#endif
    slot.worker=xTaskGetCurrentTaskHandle();
    slot.timeout=timeout;
    return WILL_OK;
}
static will_status_t run_end(void){
    will_status_t result=slot.result;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(slot.range){
        slot.phase=END_SCOPE;
        wait_result();
        slot.range=false;
        slot.count=0;
    }
#endif
    slot.worker=NULL;
    slot.phase=IDLE;
    return result;
}
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
bool will_fault_resolution_allowed(const will_wdsm_memory_t *m,will_mem_ref_t ref,uintptr_t fault){
    return slot.memory==m && slot.range && slot.phase==IN_FLIGHT &&
           ref.address==slot.fault_ref.address && ref.generation==slot.fault_ref.generation &&
           fault==(uintptr_t)slot.saved.mtval;
}
will_status_t will_vmem_run_refs(will_wdsm_memory_t *m,const will_mem_ref_t *refs,
    size_t count,uint16_t timeout,will_vmem_refs_body_t body,void *ctx){
    if(!refs || !count || count>256 || !body || !will_guard_range(m))return WILL_ERR_INVALID;
    will_status_t rc=run_begin(m,timeout);
    if(rc!=WILL_OK)return rc;
    slot.range=true;slot.count=(unsigned)count;
    memcpy(slot.ordered,refs,count*sizeof(*refs));
    slot.ref=slot.ordered[0];
    slot.phase=CHECK;
    wait_result();
    if(slot.result==WILL_OK && setjmp(slot.failure)==0)
        body(slot.ordered,count,ctx);
    return run_end();
}
#endif
will_status_t will_vmem_run(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            uint16_t timeout, will_vmem_body_t body,
                            void *ctx) {
    if(!body)return WILL_ERR_INVALID;
    will_status_t rc=run_begin(m,timeout);
    if(rc!=WILL_OK)return rc;
    slot.ref=ref;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    slot.range=will_guard_range(m);
    if(slot.range){slot.count=1;slot.ordered[0]=ref;}
#endif
    slot.phase = CHECK;
    wait_result();
    if (slot.result == WILL_OK)
        if (setjmp(slot.failure) == 0)
            body((void *)(uintptr_t)ref.address, slot.bytes, ctx);
    return run_end();
}

void __attribute__((used, noinline)) will_fault_wait(void) {
    slot.phase = REQUEST;
    wait_result();
    if (slot.result != WILL_OK) {
#ifdef CONFIG_WILL_CODE_FAULT
        extern void will_code_abandon_nested(void);
        will_code_abandon_nested();
#endif
        longjmp(slot.failure, 1);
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
    unsigned phase = slot.phase;
    if ((phase == RUNNING || phase == RETRY) && (f->mstatus & (1u << 7)) &&
        !xPortInIsrContext() && xTaskGetCurrentTaskHandle() == slot.worker) {
        bool inside=(uintptr_t)f->mtval-(uintptr_t)slot.ref.address < slot.bytes;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(slot.range && phase==RUNNING && (f->mcause==5 || f->mcause==7)){
            uintptr_t offset=(uintptr_t)f->mtval-slot.range_base;
            unsigned page=(unsigned)(offset/4096u);
            inside=offset<256u*4096u && slot.generation[page]!=0;
            if(inside){
                slot.page=(will_page_id_t)page;
                slot.fault_ref=(will_mem_ref_t){slot.range_base+(uintptr_t)page*4096u,slot.generation[page]};
            }
        }
#endif
        if (phase == RUNNING && (f->mcause == 5 || f->mcause == 7) && inside
#ifdef CONFIG_WILL_CODE_FAULT
            && will_wcode_data_fault_allowed_here()
#endif
        ) {
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
            if(f->mcause==5)++loads;else ++stores;last_pc=f->mepc;
#endif
            slot.saved = *f;
            slot.phase = TRAPPED;
            f->mepc = (long)trampoline;
            return;
        }
        if (phase == RETRY && f->mcause == 11 &&
            f->mepc == (long)will_fault_return && f->sp == slot.saved.sp) {
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
            ++restores;
#endif
            *f = slot.saved;
            slot.phase = RUNNING;
            return;
        }
    }
    __real_xt_unhandled_exception(ptr);
}
