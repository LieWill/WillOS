#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/csr.h"
#include "riscv/rvruntime-frames.h"
#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include "willos/wcode/mapping.h"
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_idf_version.h"
#ifdef CONFIG_WILL_CODE_TRAP
enum { WILL_CODE_VIRTUAL_PAGES = 32, WILL_CODE_TRAP_PA = WILL_CODE_SIZE == 16384 ? 0x2ec000 : 0x2f0000 };
#endif
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
#include "esp_mmu_map.h"
_Static_assert(CONFIG_MMU_PAGE_SIZE == WILL_CODE_SIZE, "WCODE page size");
static bool will_sdk_code_map(uint32_t va, uint32_t pa, bool enable) {
    if (!enable)
        return esp_mmu_unmap((void *)va) == ESP_OK;
    void *mapped_va = NULL;
    int flags = 0;
#ifdef CONFIG_WILL_CODE_TRAP
    if (pa == WILL_CODE_TRAP_PA)
        flags = ESP_MMU_MMAP_FLAG_PADDR_SHARED;
#endif
    if (esp_mmu_map_virt(va, pa, WILL_CODE_SIZE, MMU_TARGET_FLASH0,
                         MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ, flags,
                         &mapped_va) != ESP_OK)
        return false; /* Never unmap a conflicting owner's mapping. */
    esp_paddr_t check;
    mmu_target_t target;
    if ((uintptr_t)mapped_va == va &&
        esp_mmu_vaddr_to_paddr(mapped_va, &check, &target) == ESP_OK &&
        check == pa && target == MMU_TARGET_FLASH0)
        return true;
    if (esp_mmu_unmap(mapped_va) != ESP_OK)
        abort();
    return false;
}
#else
extern bool will_sdk_code_map(uint32_t, uint32_t, bool);
#endif
static will_port_store_t store;
static will_code_space_t *space;
static const will_code_manifest_t *directory;
static will_wcode_loader_config_t loader;
static uint64_t background_us;
static _Atomic(void *) source;
#ifdef CONFIG_WILL_CODE_TRAP
enum { LIMIT = WILL_CODE_SLOTS - 1 < WILL_CODE_VIRTUAL_PAGES ? WILL_CODE_SLOTS - 1 : WILL_CODE_VIRTUAL_PAGES };
static uintptr_t previous_entry;
static uint32_t working[64], observed;
static bool replaceable;
#ifdef CONFIG_WILL_CODE_TRAP_PROBE
static uintptr_t expected_probe;
#endif
#else
enum { LIMIT = 3 };
static uint32_t mapped[LIMIT];
#endif
enum { IDLE, CLAIMED, ACTIVE, LOAD, RETRY };
static _Atomic unsigned phase;
static atomic_bool ready;
#if WILL_WCODE_DMA_ENABLED && !defined(CONFIG_WILL_CODE_TRAP)
static bool deferred_unmap;
#endif
static TaskHandle_t worker;
static RvExcFrame saved;
static jmp_buf unwind;
static will_status_t error;
static uintptr_t held[LIMIT];
static unsigned count;
#ifdef CONFIG_WILL_CODE_TRAP
#include "trap_page.inc"
#else
#define SLOTS(X) X(0, 7) X(1, 12) X(2, 13)
#define ACCESS (PMA_NAPOT | PMA_EN | PMA_R | PMA_X)
static bool grant(unsigned i, uint32_t va) {
    uint32_t addr = (va | 32767u) >> 2;
    switch (i) {
#define SET(k, n)                                                              \
    case k:                                                                    \
        RV_WRITE_CSR(CSR_PMACFG(n), 0);                                        \
        if (RV_READ_CSR(CSR_PMACFG(n)))                                        \
            abort();                                                           \
        if (!va)                                                               \
            return true;                                                       \
        RV_WRITE_CSR(CSR_PMAADDR(n), addr);                                    \
        RV_WRITE_CSR(CSR_PMACFG(n), ACCESS);                                   \
        return RV_READ_CSR(CSR_PMACFG(n)) == ACCESS &&                         \
               RV_READ_CSR(CSR_PMAADDR(n)) == addr;
        SLOTS(SET)
#undef SET
    default:
        return false;
    }
}
static bool map_rx(void *ctx, unsigned a, uintptr_t v) {
    (void)ctx;
    for (unsigned i = 0; i < 3; i++)
        if (!mapped[i]) {
            if (!will_sdk_code_map(v, store.partition->address + a, true))
                return false;
            if (!grant(i, v)) {
                grant(i, 0);
                if (!will_sdk_code_map(v, 0, false))
                    abort();
                return false;
            }
            asm volatile("fence iorw,iorw; fence.i" ::: "memory");
            mapped[i] = v;
            return true;
        }
    return false;
}
static bool unmap(void *ctx, uintptr_t v) {
    (void)ctx;
    for (unsigned i = 0; i < 3; i++)
        if (mapped[i] == v) {
            grant(i, 0);
            asm volatile("fence iorw,iorw; fence.i" ::: "memory");
            if (!will_sdk_code_map(v, 0, false))
                abort();
            mapped[i] = 0;
            return true;
        }
    return false;
}
#endif
bool will_wcode_faultable(void) { return ready; }
will_code_stats_t will_wcode_fault_stats(void) {
    unsigned idle = IDLE;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return (will_code_stats_t){0};
    will_code_stats_t stats = space ? will_wcode_stats(space) : (will_code_stats_t){0};
    stats.background_us = background_us;
    phase = IDLE;
    return stats;
}
static will_status_t start_loader(const will_code_manifest_t *m,
                                  const will_wcode_loader_config_t *config) {
    if (space)
        return WILL_ERR_BUSY;
    will_code_backend_t b;
    if (!will_wcode_flash_backend(&store, &b))
        return WILL_ERR_IO;
#ifndef CONFIG_WILL_CODE_TRAP
    if (RV_READ_CSR(CSR_PMACFG(7)) || RV_READ_CSR(CSR_PMACFG(12)) ||
        RV_READ_CSR(CSR_PMACFG(13)) || RV_READ_CSR(CSR_PMACFG(14)) ||
        !(RV_READ_CSR(CSR_PMACFG(15)) & PMA_L))
        return WILL_ERR_UNSUPPORTED;
    uint32_t addr = (WILL_CODE_BASE | 0xfffffu) >> 2;
    RV_WRITE_CSR(CSR_PMAADDR(14), addr);
    RV_WRITE_CSR(CSR_PMACFG(14), PMA_NAPOT | PMA_EN);
    if (RV_READ_CSR(CSR_PMAADDR(14)) != addr ||
        RV_READ_CSR(CSR_PMACFG(14)) != (PMA_NAPOT | PMA_EN))
        return WILL_ERR_UNSUPPORTED;
#endif
    b.map_rx = map_rx;
    b.unmap = unmap;
    b.mappings = LIMIT;
    space = will_wcode_open(m, b);
    if (space && will_wcode_configure_io(space, &config->io) != WILL_OK) {
        will_wcode_close(space);
        space = NULL;
    }
#ifdef CONFIG_WILL_CODE_TRAP
    if (!space || !init_aliases()) {
        if (space)
            will_wcode_close(space);
        space = NULL;
        return WILL_ERR_IO;
    }
#else
    if (!space) {
        RV_WRITE_CSR(CSR_PMACFG(14), 0);
        return WILL_ERR_IO;
    }
#endif
#if WILL_WCODE_DMA_ENABLED && !defined(CONFIG_WILL_CODE_TRAP)
    deferred_unmap = false;
#endif
    directory = m;
    loader = *config;
    background_us = 0;
    source = config->ctx;
    ready = true;
    return WILL_OK;
}
will_status_t will_wcode_start_configured(const will_code_manifest_t *m,
                                          const will_wcode_loader_config_t *c) {
    if (!c || (!!c->async_pull.begin != !!c->async_pull.finish) ||
        ((c->io.write_quantum | c->io.bounce_bytes) & 3u) ||
        c->io.write_quantum > 8192 || c->io.bounce_bytes > 1024)
        return WILL_ERR_INVALID;
    unsigned idle = IDLE;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    will_status_t rc = start_loader(m, c);
    phase = IDLE;
    return rc;
}
will_status_t will_wcode_background_step(bool demand, bool idle, bool pressure) {
    unsigned state = IDLE;
    if (xPortInIsrContext() || !xPortCanYield()) return WILL_ERR_INVALID;
    if (!atomic_compare_exchange_strong(&phase, &state, CLAIMED))
        return WILL_ERR_BUSY;
    int64_t start = esp_timer_get_time();
    will_status_t rc = space ? will_wcode_preerase_step(space, demand, idle, pressure)
                             : WILL_ERR_INVALID;
    background_us += esp_timer_get_time() - start;
    phase = IDLE;
    return rc;
}
will_status_t will_wcode_start_with_plan(const will_code_manifest_t *m,
    will_code_pull_t fetch, void *ctx, will_code_batch_t batch,
    const will_code_pull_async_t *async, will_code_plan_t plan) {
    will_wcode_loader_config_t c = {
        .pull = fetch, .ctx = ctx, .batch = batch, .planner = plan,
        .io = {.write_quantum = 1024, .bounce_bytes = 1024},
    };
    if (async && async->begin && async->finish) c.async_pull = *async;
    return will_wcode_start_configured(m, &c);
}
will_status_t will_wcode_start_with_pipeline(const will_code_manifest_t *m,
    will_code_pull_t fetch, void *ctx, will_code_batch_t batch,
    const will_code_pull_async_t *async) {
    return will_wcode_start_with_plan(m, fetch, ctx, batch, async, NULL);
}
will_status_t will_wcode_start_with_batch(const will_code_manifest_t *m,
                                          will_code_pull_t fetch, void *ctx,
                                          will_code_batch_t batch) {
    return will_wcode_start_with_pipeline(m, fetch, ctx, batch, NULL);
}
will_status_t will_wcode_start(const will_code_manifest_t *m,
                               will_code_pull_t fetch, void *ctx) {
    return will_wcode_start_with_batch(m, fetch, ctx, NULL);
}
will_status_t will_wcode_stop(void *ctx) {
    /* An unrelated loader must not block runtime rollback. */
    if (source != ctx)
        return WILL_OK;
    unsigned idle = IDLE;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    will_status_t rc = WILL_OK;
    if (space && source == ctx) {
        ready = false;
        rc = will_wcode_close(space);
        if (rc != WILL_OK) {
            phase = IDLE;
            return rc;
        }
#ifdef CONFIG_WILL_CODE_TRAP
        /* Closing replaces every real mapping with a trap alias. */
        for (unsigned i = 0; i < VIRTUAL_PAGES; ++i) {
            uintptr_t va = WILL_CODE_BASE + i * WILL_CODE_SIZE;
            if (!alias_matches(va, TRAP_PA) || !will_sdk_code_map(va, 0, false))
                abort();
        }
        trap_mask = 0;
        previous_entry = 0;
        memset(working, 0, sizeof working);
#else
        RV_WRITE_CSR(CSR_PMACFG(14), 0);
#endif
        asm volatile("fence iorw,iorw; fence.i" ::: "memory");
        space = NULL;
        directory = NULL;
        loader = (will_wcode_loader_config_t){0};
        source = NULL;
    }
    phase = IDLE;
    return rc;
}
void __attribute__((used, noinline)) will_code_wait(void) {
    uintptr_t pc = saved.mepc;
#ifdef CONFIG_WILL_CODE_FAULT_TRACE
#ifdef CONFIG_WILL_CODE_TRAP_SWEEP
    if (!expected_probe || !(pc & (WILL_CODE_SIZE - 1u)) || pc != expected_probe)
#endif
        printf("code_fault,mcause=%lu,mepc=%08lx,mtval=%08lx\n",
               (unsigned long)saved.mcause, (unsigned long)pc,
               (unsigned long)saved.mtval);
#endif
#ifdef CONFIG_WILL_CODE_TRAP_PROBE
    if (expected_probe) {
        error =
            pc == expected_probe && saved.mcause == 2 ? WILL_OK : WILL_ERR_IO;
        longjmp(unwind, 1);
    }
#endif
    if (count == LIMIT) {
        error = WILL_ERR_NO_SPACE;
        longjmp(unwind, 1);
    }
    for (unsigned i = 0; i < count; i++)
        if ((held[i] / WILL_CODE_SIZE) == (pc / WILL_CODE_SIZE)) {
            error = WILL_ERR_IO;
            longjmp(unwind, 1);
        }
    error = will_wcode_acquire_lazy(space, pc, &loader);
    if (error)
        longjmp(unwind, 1);
#ifdef CONFIG_WILL_CODE_TRAP
    observed |= UINT32_C(1) << ((pc - WILL_CODE_BASE) / WILL_CODE_SIZE);
    if (replaceable) {
        /* Only this worker can change mappings, while stopped at a fault. */
        if (will_wcode_release_page(space, pc)) {
            error = WILL_ERR_IO;
            longjmp(unwind, 1);
        }
    } else
#endif
        held[count++] = pc;
    phase = RETRY;
}
extern char will_code_return[];
static void IRAM_ATTR __attribute__((naked)) resume_gate(void) {
    asm volatile("call will_code_wait\n.global "
                 "will_code_return\nwill_code_return: ecall\nunimp\n");
}
extern void __real_xt_unhandled_exception(void *);
#ifdef CONFIG_WILL_PMA_WINDOW
extern void will_data_exception(void *);
void will_code_abandon_nested(void) {
    if (phase != ACTIVE || worker != xTaskGetCurrentTaskHandle())
        return;
    while (count)
        will_wcode_release_page(space, held[--count]);
    previous_entry = 0;
    worker = NULL;
    phase = IDLE;
}
#endif
void IRAM_ATTR __wrap_xt_unhandled_exception(void *ptr) {
    RvExcFrame *f = ptr;
    unsigned state = phase;
    if ((state == ACTIVE || state == RETRY) && (f->mstatus & (1u << 7)) &&
        !xPortInIsrContext() && xTaskGetCurrentTaskHandle() == worker) {
        uint32_t offset = (uint32_t)f->mepc - WILL_CODE_BASE;
        if (state == ACTIVE && offset < 32 * WILL_CODE_SIZE &&
#ifdef CONFIG_WILL_CODE_TRAP
            !(offset & 1) && f->mcause == 2 &&
            (atomic_load_explicit(&trap_mask, memory_order_relaxed) &
             (UINT32_C(1) << (offset / WILL_CODE_SIZE)))
#else
            f->mcause == 1
#endif
        ) {
            saved = *f;
            phase = LOAD;
            f->mepc = (long)resume_gate;
            return;
        }
        if (state == RETRY && f->mcause == 11 &&
            f->mepc == (long)will_code_return && f->sp == saved.sp) {
            *f = saved;
            phase = ACTIVE;
            return;
        }
    }
#ifdef CONFIG_WILL_PMA_WINDOW
    will_data_exception(ptr);
#else
    __real_xt_unhandled_exception(ptr);
#endif
}
static will_status_t execute(bool dynamic, uint32_t id, uint32_t v, uintptr_t a,
                             uintptr_t b, uintptr_t c, uint32_t *out,
                             const will_code_manifest_t *expected,
                             will_wcode_stub_body_t body, void *ctx) {
    if ((!out && !body) || xPortInIsrContext() || !xPortCanYield())
        return WILL_ERR_INVALID;
    unsigned idle = IDLE;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    uintptr_t pc;
    will_status_t rc = !ready ? WILL_ERR_OFFLINE
                       : expected && expected != directory
                           ? WILL_ERR_STALE
                           : will_wcode_resolve(directory, id, v, &pc);
    if (rc) {
        phase = IDLE;
        return rc;
    }
#if WILL_WCODE_DMA_ENABLED
    /* A prior timeout may leave hardware reading the loader's buffer.
     * Even warm direct calls must not bypass this completion barrier. */
    rc = will_wcode_dma_quiesce(space);
    if (rc) {
        phase = IDLE;
        return rc;
    }
#ifndef CONFIG_WILL_CODE_TRAP
    if (deferred_unmap) {
        if (will_wcode_unmap_idle(space) != WILL_OK) abort();
        deferred_unmap = false;
    }
#endif
#endif
    worker = xTaskGetCurrentTaskHandle();
    error = WILL_OK;
#ifdef CONFIG_WILL_CODE_TRAP
    /* Warm calls bypass the handler. Protect all possible return addresses.
     * For oversized catalogs, start a new working set on entry change. */
    unsigned index = 0;
    while (index < directory->functions && directory->entries[index].id != id)
        ++index;
    replaceable = dynamic;
    observed = UINT32_C(1) << ((pc - WILL_CODE_BASE) / WILL_CODE_SIZE);
    will_wcode_prefer(space, working[index]);
    if (!dynamic && directory->count > LIMIT && previous_entry != pc &&
        will_wcode_unmap_idle(space) != WILL_OK) {
        worker = NULL;
        phase = IDLE;
        return WILL_ERR_IO;
    }
    previous_entry = dynamic ? 0 : pc;
    count = dynamic ? 0 : will_wcode_pin_mapped(space, held, LIMIT);
#else
    (void)dynamic;
#endif
    if (!setjmp(unwind)) {
        phase = ACTIVE;
        if (body)
            error = body(pc, ctx);
        else
            *out = ((uint32_t (*)(uintptr_t, uintptr_t, uintptr_t))pc)(a, b, c);
    }
    phase = CLAIMED;
    while (count)
        will_wcode_release_page(space, held[--count]);
#ifdef CONFIG_WILL_CODE_TRAP
    if (!error)
        working[index] |= observed;
    /* Never replay a possibly side-effecting operation automatically. */
    if (error == WILL_ERR_NO_SPACE)
        previous_entry = 0;
#else
    /* Remove executable aliases so every page touched in the next scope is
     * pinned. */
    will_status_t unmap = will_wcode_unmap_idle(space);
#if WILL_WCODE_DMA_ENABLED
    if (unmap == WILL_ERR_BUSY) {
        /* Pending DMA: preserve the original scope failure and defer
         * clearing aliases. The entry barrier prevents another scope. */
        deferred_unmap = true;
        if (error == WILL_OK) error = WILL_ERR_BUSY;
    } else
#endif
    if (unmap != WILL_OK)
        abort();
#endif
    rc = error;
    worker = NULL;
    phase = IDLE;
    return rc;
}

will_status_t will_wcode_run(uint32_t id, uint32_t v, uintptr_t a, uintptr_t b,
                             uintptr_t c, uint32_t *out) {
    return execute(false, id, v, a, b, c, out, NULL, NULL, NULL);
}
will_status_t will_wcode_controlled_call(const will_code_manifest_t *m,
                                         uint32_t id, uint32_t version,
                                         will_wcode_stub_body_t body,
                                         void *ctx) {
    if (!m || !body)
        return WILL_ERR_INVALID;
    return execute(false, id, version, 0, 0, 0, NULL, m, body, ctx);
}
#ifdef CONFIG_WILL_CODE_TRAP
will_status_t will_wcode_run_replaceable(uint32_t id, uint32_t v, uintptr_t a,
                                         uintptr_t b, uintptr_t c,
                                         uint32_t *out) {
    return execute(true, id, v, a, b, c, out, NULL, NULL, NULL);
}
#endif
#ifdef CONFIG_WILL_CODE_TRAP_PROBE
will_status_t will_wcode_probe_trap(uintptr_t pc) {
    unsigned idle = IDLE;
    if (!ready || (pc & 1) || pc - WILL_CODE_BASE >= 32 * WILL_CODE_SIZE ||
        xPortInIsrContext() || !xPortCanYield())
        return WILL_ERR_INVALID;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
#if WILL_WCODE_DMA_ENABLED
    will_status_t drained = will_wcode_dma_quiesce(space);
    if (drained) {
        phase = IDLE;
        return drained;
    }
#endif
    if (!ready || trap_mask != UINT32_MAX ||
        !alias_matches(pc & ~(uintptr_t)(WILL_CODE_SIZE - 1), TRAP_PA)) {
        phase = IDLE;
        return WILL_ERR_IO;
    }
    worker = xTaskGetCurrentTaskHandle();
    expected_probe = pc;
    error = WILL_ERR_IO;
    if (!setjmp(unwind)) {
        phase = ACTIVE;
        ((void (*)(void))pc)();
    }
    phase = CLAIMED;
    expected_probe = 0;
    worker = NULL;
    will_status_t rc = error;
    phase = IDLE;
    return rc;
}
#endif
