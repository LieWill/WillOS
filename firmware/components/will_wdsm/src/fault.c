#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "memory_internal.h"
#include "willos/net/wcp_espnow.h"
#include "riscv/rvruntime-frames.h"
#include <setjmp.h>
#include <stdatomic.h>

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
    FAILED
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

void will_fault_start(will_wdsm_memory_t *m) {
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
    return slot.memory == m && slot.phase >= RUNNING && page == slot.page;
}

static void complete(will_status_t status, will_page_id_t page, void *ctx) {
    (void)page;
    (void)ctx;
    slot.result = status;
    slot.phase = status != WILL_OK     ? FAILED
                 : slot.phase == CHECK ? RUNNING
                                       : RETRY;
    xSemaphoreGive(slot.wake);
}
bool will_fault_ready(const will_wdsm_memory_t *m) {
    unsigned phase = slot.phase;
    return slot.memory == m && (phase == CHECK || phase == REQUEST);
}

void will_fault_poll(will_wdsm_memory_t *m) {
    if (slot.memory != m)
        return;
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
        will_status_t status = will_vmem_resolve(m, slot.ref, slot.saved.mtval,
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
will_status_t will_vmem_run(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            uint16_t timeout, will_vmem_body_t body,
                            void *ctx) {
    if (!m || m != slot.memory || !timeout || !body || xPortInIsrContext() ||
        !xPortCanYield() || xTaskGetCurrentTaskHandle() == slot.service ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
        return WILL_ERR_INVALID;
    unsigned idle = IDLE;
    if (!atomic_compare_exchange_strong(&slot.phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    slot.worker = xTaskGetCurrentTaskHandle();
    slot.ref = ref;
    slot.timeout = timeout;
    slot.phase = CHECK;
    wait_result();
    if (slot.result == WILL_OK)
        if (setjmp(slot.failure) == 0)
            body((void *)(uintptr_t)ref.address, slot.bytes, ctx);
    will_status_t result = slot.result;
    slot.phase = IDLE;
    return result;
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
        if (phase == RUNNING && (f->mcause == 5 || f->mcause == 7) &&
            (uintptr_t)f->mtval - (uintptr_t)slot.ref.address < slot.bytes) {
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
