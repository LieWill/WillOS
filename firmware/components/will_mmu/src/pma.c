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
#define DENY (PMA_NAPOT | PMA_EN)
bool will_pma_set(unsigned page, bool enable) {
    uint32_t value = enable ? 0 : DENY;
    if (!active || page >= 4)
        return false;
    if (config(page, value) != value) {
        if (config(page, DENY) != DENY)
            abort();
        return false;
    }
    return true;
}
bool will_pma_start(will_mmu_window_t *w) {
    uintptr_t base = (uintptr_t)w->application;
    if (active || w->pages != 4 || base < SOC_IROM_LOW ||
        base + 4 * w->page_size > SOC_IROM_HIGH ||
        RV_READ_CSR(CSR_PMACFG(15)) !=
            (PMA_NAPOT | PMA_L | PMA_EN | PMA_R | PMA_W | PMA_X) ||
        RV_READ_CSR(CSR_PMAADDR(15)) !=
            ((SOC_IROM_LOW | ((SOC_IROM_HIGH - SOC_IROM_LOW) / 2 - 1)) >> 2))
        return false;
#define CHECK(i, n)                                                            \
    if (RV_READ_CSR(CSR_PMACFG(n)) || RV_READ_CSR(CSR_PMAADDR(n)))             \
        return false;
    SLOTS(CHECK)
#undef CHECK
    active = true;
    // With NAPOT off, C61 masks the low address bits on readback. Verify after
    // arming.
#define ARM(i, n)                                                              \
    do {                                                                       \
        uint32_t a =                                                           \
            ((base + i * w->page_size) | (w->page_size / 2 - 1)) >> 2;         \
        RV_WRITE_CSR(CSR_PMAADDR(n), a);                                       \
        if (!will_pma_set(i, false)) { will_pma_stop(); return false; }                                                \
        if (RV_READ_CSR(CSR_PMAADDR(n)) != a) {                                \
            will_pma_stop();                                                   \
            return false;                                                      \
        }                                                                      \
    } while (0);
    SLOTS(ARM)
#undef ARM
    return true;
}
void will_pma_stop(void) {
#define CLEAR(i, n)                                                            \
    if (!will_pma_set(i, true)) abort();                                                     \
    RV_WRITE_CSR(CSR_PMAADDR(n), 0);
    SLOTS(CLEAR)
#undef CLEAR
    active = false;
}
// M-mode is also subject to PMA. Only open a denied region while this
// CPU cannot switch tasks. No callbacks, allocation or WCP inside.
bool IRAM_ATTR will_pma_copy(unsigned page, void *shared, void *local,
                             size_t bytes, bool to_window) {
    uint8_t *s = shared, *p = local;
    while (bytes) {
        size_t n = bytes > CONFIG_WILL_PMA_COPY_CHUNK ? CONFIG_WILL_PMA_COPY_CHUNK : bytes;
        unsigned saved;
        asm volatile("csrrci %0, mstatus, 8" : "=r"(saved)::"memory");
        uint32_t begin = RV_READ_CSR(mcycle);
        if (config(page, 0) != 0) {
            if (config(page, DENY) != DENY)
                abort();
            if (saved & 8)
                asm volatile("csrsi mstatus, 8" ::: "memory");
            return false;
        }
        if (!p)
            memset(s, 0, n);
        else if (to_window)
            memcpy(s, p, n);
        else
            memcpy(p, s, n);
        if (config(page, DENY) != DENY)
            abort();
        uint32_t cycles = RV_READ_CSR(mcycle) - begin;
        if (cycles > peak)
            peak = cycles;
        if (saved & 8)
            asm volatile("csrsi mstatus, 8" ::: "memory");
        s += n;
        if (p)
            p += n;
        bytes -= n;
    }
    return true;
}
