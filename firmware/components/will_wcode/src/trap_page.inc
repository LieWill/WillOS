/* Included only by the C61 exception backend. All MMU updates run on the
 * single loader task outside exception context. No Flash I/O in the handler. */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 1, 1)
#error "Shared trap aliases require patched ESP-IDF 6.1.1"
#endif
#include <string.h>
#include "willos/port/flash_gate.h"
enum { TRAP_PA = WILL_CODE_TRAP_PA, VIRTUAL_PAGES = WILL_CODE_VIRTUAL_PAGES };
static _Atomic uint32_t trap_mask;
static uint32_t real_pa[VIRTUAL_PAGES];
static bool zero_page_locked(const esp_partition_t *part,bool allow_init) {
    static const uint8_t zeros[512];
    uint8_t buf[sizeof zeros];
    bool all_zero = true, all_erased = true;
    /* Inspect the whole dedicated guard before deciding to initialize. An
     * interrupted initialization or non-guard contents are never erased. */
    for (unsigned off = 0; off < WILL_CODE_SIZE; off += sizeof buf) {
        if (esp_partition_read(part, off, buf, sizeof buf) != ESP_OK)
            return false;
        for (unsigned i = 0; i < sizeof buf; ++i) {
            all_zero &= buf[i] == 0;
            all_erased &= buf[i] == 0xff;
        }
    }
    if (all_zero)
        return true;
    if (!allow_init || !all_erased || part->readonly || part->erase_size != 4096)
        return false;
    /* NOR is already erased: only program 1->0, no erase cycle. */
    for (unsigned off = 0; off < WILL_CODE_SIZE; off += sizeof zeros)
        if (esp_partition_write(part, off, zeros, sizeof zeros) != ESP_OK)
            return false;
    for (unsigned off = 0; off < WILL_CODE_SIZE; off += sizeof buf)
        if (esp_partition_read(part, off, buf, sizeof buf) != ESP_OK ||
            memcmp(buf, zeros, sizeof buf))
            return false;
    return true;
}
static bool zero_page(const esp_partition_t *part,bool allow_init) {
    if (!will_port_flash_gate_enter()) return false;
    bool ok = zero_page_locked(part,allow_init);
    will_port_flash_gate_leave();
    return ok;
}
static bool alias_matches(uintptr_t va, uint32_t pa) {
    esp_paddr_t actual;
    mmu_target_t target;
    return esp_mmu_vaddr_to_paddr((void *)va, &actual, &target) == ESP_OK &&
           target == MMU_TARGET_FLASH0 && actual == pa;
}
static bool init_aliases(bool allow_init) {
    if (!will_port_flash_gate_enter()) return false;
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, WILL_CODE_SIZE == 16384 ? "will_trap16" : "will_trap");
    will_port_flash_gate_leave();
    if (!part || part->address != TRAP_PA || part->size != WILL_CODE_SIZE ||
        part->encrypted || !zero_page(part,allow_init))
        return false;
    unsigned n = 0;
    for (; n < VIRTUAL_PAGES; ++n)
        if (!will_sdk_code_map(WILL_CODE_BASE + n * WILL_CODE_SIZE, TRAP_PA,
                               true))
            goto rollback;
    for (unsigned i = 0; i < n; ++i) {
        uintptr_t va = WILL_CODE_BASE + i * WILL_CODE_SIZE;
        esp_paddr_t pa = 0;
        mmu_target_t target;
        if (esp_mmu_vaddr_to_paddr((void *)va, &pa, &target) != ESP_OK ||
            target != MMU_TARGET_FLASH0 || pa != TRAP_PA)
            goto rollback;
#ifdef CONFIG_WILL_CODE_FAULT_TRACE
        printf("alias,index=%u,va=%08lx,pa=%08lx,target=FLASH0\n", i,
               (unsigned long)va, (unsigned long)pa);
#endif
    }
    asm volatile("fence iorw,iorw; fence.i" ::: "memory");
    trap_mask = UINT32_MAX;
    return true;
rollback:
    while (n)
        if (!will_sdk_code_map(WILL_CODE_BASE + --n * WILL_CODE_SIZE, 0, false))
            abort();
    return false;
}
static bool replace_alias(uintptr_t va, uint32_t pa) {
    unsigned i = (va - WILL_CODE_BASE) / WILL_CODE_SIZE;
    if (i >= VIRTUAL_PAGES || va % WILL_CODE_SIZE)
        return false;
    uint32_t bit = UINT32_C(1) << i;
    bool was_trap = (trap_mask & bit) != 0;
    uint32_t old = was_trap ? TRAP_PA : real_pa[i];
    if (was_trap == (pa == TRAP_PA) || !alias_matches(va, old))
        return false;
    if (!will_sdk_code_map(va, 0, false))
        return false;
    /* IDF s_do_mapping invalidates this virtual range with cache stopped. */
    bool ok = will_sdk_code_map(va, pa, true);
    if (!ok && !will_sdk_code_map(va, old, true))
        abort();
    asm volatile("fence iorw,iorw; fence.i" ::: "memory");
    if (ok) {
        real_pa[i] = pa == TRAP_PA ? 0 : pa;
        trap_mask = was_trap ? trap_mask & ~bit : trap_mask | bit;
    }
    return ok;
}
static bool map_rx(void *ctx, unsigned a, uintptr_t va) {
    (void)ctx;
    return replace_alias(va, store.partition->address + a);
}
static bool unmap(void *ctx, uintptr_t va) {
    (void)ctx;
    return replace_alias(va, TRAP_PA);
}
