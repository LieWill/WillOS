#include "pma.h"
#include "sdkconfig.h"
_Static_assert(CONFIG_WILL_PMA_COPY_CHUNK == 256 ||
               CONFIG_WILL_PMA_COPY_CHUNK == 512 ||
               CONFIG_WILL_PMA_COPY_CHUNK == 1024, "Unsupported PMA chunk");
static uint32_t peak;
uint32_t will_pma_peak_cycles(void) { return peak; }
#include "esp_attr.h"
#include "riscv/csr.h"
#include "soc/soc.h"
#include <stdlib.h>
#include <string.h>

// Only valid with the lab SDK layout, on the single-core C61.
// Entries 8..11 retain the IDF peripheral/gap policy.
#define SLOTS(X) X(0, 7) X(1, 12) X(2, 13) X(3, 14)
static bool active;
static inline __attribute__((always_inline)) uint32_t config(unsigned page,
                                                             uint32_t next) {
    uint32_t result;
    asm volatile("fence iorw, iorw" ::: "memory");
    switch (page) {
#define SET(i, n)                                                              \
    case i:                                                                    \
        RV_WRITE_CSR(CSR_PMACFG(n), next);                                     \
        result = RV_READ_CSR(CSR_PMACFG(n));                                   \
        break;
        SLOTS(SET)
#undef SET
    default:
        return UINT32_MAX;
    }
    asm volatile("fence iorw, iorw" ::: "memory");
    return result;
}
#include "willos/mmu/buddy.h"
#define DENY (PMA_NAPOT | PMA_EN)
#define RW (DENY | PMA_R | PMA_W)
static will_regions_t regions;
static uintptr_t base;
static size_t unit;

static inline unsigned lock(void) {
    unsigned saved;
    asm volatile("csrrci %0, mstatus, 8" : "=r"(saved)::"memory");
    return saved;
}
static inline void unlock(unsigned saved) {
    if (saved & 8) asm volatile("csrsi mstatus, 8" ::: "memory");
}
static void IRAM_ATTR program(unsigned slot, will_block_t b, unsigned flags) {
    if (config(slot,0)) abort();
    unsigned addr = b.count ? ((base + b.first*unit) | (unit*b.count/2-1)) >> 2 : 0;
    switch(slot) {
#define WRITE(i,n) case i: RV_WRITE_CSR(CSR_PMAADDR(n),addr); break;
    SLOTS(WRITE)
#undef WRITE
    default: abort();
    }
    if (!b.count) return;
    if (config(slot,flags)!=flags) abort();
    switch(slot) {
#define VERIFY(i,n) case i: if (RV_READ_CSR(CSR_PMAADDR(n))!=addr) abort(); break;
    SLOTS(VERIFY)
#undef VERIFY
    }
}
bool will_pma_start(will_mmu_window_t *w) {
    if (active || RV_READ_CSR(CSR_PMACFG(15)) !=
        (PMA_NAPOT|PMA_L|PMA_EN|PMA_R|PMA_W|PMA_X) ||
        RV_READ_CSR(CSR_PMAADDR(15)) !=
        ((SOC_IROM_LOW | ((SOC_IROM_HIGH-SOC_IROM_LOW)/2-1))>>2)) return false;
#define CHECK(i,n) if (RV_READ_CSR(CSR_PMACFG(n)) || RV_READ_CSR(CSR_PMAADDR(n))) return false;
    SLOTS(CHECK)
#undef CHECK
    base=(uintptr_t)w->application;
    unit=w->page_size;
    regions=(will_regions_t){0};
    program(3,(will_block_t){0,16},DENY);
    active=true;
    return true;
}
bool will_pma_set(unsigned page, bool enable) {
    if (!active || page>=16 || (enable && !(will_frame_mask() & (1u<<page)))) return false;
    /* An unchanged mask can still reorder the hardware slots. The copy
     * path borrows slot 0 and must restore the exact programmed block. */
    bool rebuild = !enable || !(regions.allowed & (1u << page));
    will_region_set(&regions,page,enable);
    if (rebuild) {
        unsigned saved=lock();
        for (unsigned i=0;i<3;i++) program(i,regions.slot[i],RW);
        unlock(saved);
    }
    return true;
}
void will_pma_pin(unsigned page, bool pin) {
    regions.pinned=pin ? 1u<<page : 0;
}
void will_pma_stop(void) {
    if (will_frame_mask()) abort();
    for (unsigned i=0;i<4;i++) program(i,(will_block_t){0},0);
    active=false;
}
will_pma_stats_t will_pma_stats(void) {
    return (will_pma_stats_t){will_frame_mask(),regions.eligible,regions.allowed,
                              regions.hits,regions.misses,regions.drops};
}
bool IRAM_ATTR will_pma_copy(unsigned page,void *shared,void *local,size_t bytes,bool to_window) {
    if (!active || page>=16 || !(will_frame_mask()&(1u<<page))) return false;
    uint8_t *s=shared,*p=local;
    while (bytes) {
        size_t n=bytes>CONFIG_WILL_PMA_COPY_CHUNK ? CONFIG_WILL_PMA_COPY_CHUNK : bytes;
        unsigned saved=lock();
        uint32_t begin=RV_READ_CSR(mcycle);
        program(0,(will_block_t){page,1},RW);
        if (!p) memset(s,0,n);
        else if (to_window) memcpy(s,p,n);
        else memcpy(p,s,n);
        program(0,regions.slot[0],RW);
        uint32_t cycles=RV_READ_CSR(mcycle)-begin;
        if (cycles>peak) peak=cycles;
        unlock(saved);
        if (p) p+=n;
        s+=n;
        bytes-=n;
    }
    return true;
}
