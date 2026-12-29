#include "willos/wcode/mapping.h"
#include <stdlib.h>
#include "esp_mmu_map.h"
#include "esp_ota_ops.h"
#include "soc/ext_mem_defs.h"

static will_status_t status_from_port(esp_err_t status) {
    switch (status) {
    case ESP_OK:
        return WILL_OK;
    case ESP_ERR_NOT_SUPPORTED:
        return WILL_ERR_UNSUPPORTED;
    case ESP_ERR_INVALID_ARG:
        return WILL_ERR_INVALID;
    case ESP_ERR_NO_MEM:
        return WILL_ERR_NO_SPACE;
    default:
        return WILL_ERR_IO;
    }
}

static will_status_t map(void *ctx, const will_wcode_storage_t *storage,
                         uintptr_t *handle) {
    will_port_mapping_t *mapping = calloc(1, sizeof(*mapping));
    if (!mapping)
        return WILL_ERR_NO_SPACE;
    esp_err_t status =
        will_port_exec_map(ctx, storage->offset, storage->size, mapping);
    if (status == ESP_OK && (uintptr_t)mapping->data != storage->load_address)
        status = ESP_ERR_INVALID_STATE;
    if (status == ESP_OK)
        status =
            will_port_instruction_sync((void *)mapping->data, storage->size);
    if (status == ESP_OK)
        *handle = (uintptr_t)mapping;
    else {
        will_port_store_unmap(mapping);
        free(mapping);
    }
    return status_from_port(status);
}

static will_status_t unmap(void *ctx, uintptr_t handle) {
    (void)ctx;
    will_port_mapping_t *mapping = (will_port_mapping_t *)handle;
    will_port_store_unmap(mapping);
    free(mapping);
    return WILL_OK;
}

will_wcode_mapper_t will_wcode_flash_mapper(will_port_store_t *store) {
    return (will_wcode_mapper_t){.ctx = store, .map = map, .unmap = unmap};
}

static bool page_read(void *c, unsigned a, void *b, size_t n) {
    return will_port_store_read(c, a, b, n) == ESP_OK;
}
static bool page_write(void *c, unsigned a, const void *b, size_t n) {
    return will_port_store_write(c, a, b, n) == ESP_OK;
}
static bool page_erase(void *c, unsigned a, size_t n) {
    return will_port_store_erase(c, a, n) == ESP_OK;
}
bool will_wcode_flash_backend(will_port_store_t *store,
                              will_code_backend_t *out) {
    if (!store || !out || will_port_store_open(WILL_CODE_SIZE == 16384 ? "will_code16" : "will_code", store) != ESP_OK ||
        store->partition->address % WILL_CODE_SIZE ||
        store->partition->size < WILL_CODE_STORAGE_BYTES ||
        store->partition->erase_size != 4096 ||
        store->partition->readonly || store->partition->encrypted)
        return false;
    *out = (will_code_backend_t){.ctx = store,
                                 .read = page_read,
                                 .write = page_write,
                                 .erase = page_erase};
    return true;
}


#if CONFIG_IDF_TARGET_ESP32C61
static bool fixed_alias(unsigned pa,uintptr_t va) {
    if(SOC_MMU_PAGE_SIZE!=WILL_CODE_SIZE || va<WILL_CODE_BASE ||
       va-WILL_CODE_BASE>=32u*WILL_CODE_SIZE || va%WILL_CODE_SIZE ||
       pa%WILL_CODE_SIZE) return false;
    void *ptr=NULL;
    /* Do not unmap on ESP_ERR_INVALID_STATE: ptr may be somebody else's
       original mapping. Only undo a mapping installed by this call. */
    if(esp_mmu_map_virt(va,pa,WILL_CODE_SIZE,MMU_TARGET_FLASH0,
        MMU_MEM_CAP_EXEC|MMU_MEM_CAP_READ,0,&ptr)!=ESP_OK) return false;
    esp_paddr_t actual; mmu_target_t target;
    if((uintptr_t)ptr!=va||esp_mmu_vaddr_to_paddr(ptr,&actual,&target)!=ESP_OK||
       actual!=pa||target!=MMU_TARGET_FLASH0) {
        esp_mmu_unmap(ptr); return false;
    }
    /* IDF installs the page and invalidates the mapping; order subsequent
       instruction fetches on this RV32 hart. */
    asm volatile("fence iorw,iorw; fence.i" ::: "memory");
    return true;
}
static bool explicit_cache_map(void *ctx,unsigned off,uintptr_t va) {
    will_port_store_t *s=ctx;
    return off>=WILL_CODE_INDEX_BYTES && off<=s->partition->size-WILL_CODE_SIZE &&
        fixed_alias(s->partition->address+off,va);
}
static bool explicit_unmap(void *ctx,uintptr_t va) {
    (void)ctx;
    return esp_mmu_unmap((void *)va)==ESP_OK;
}
/* Dedicated page must lie wholly in immutable App rodata, with a real
 * contiguous Flash target and congruent 16K page boundaries. A PSRAM copy,
 * unrelated mmap, unaligned symbol or partial image is not a source. */
static bool local_phys(const void *source,size_t size,unsigned *pa) {
    extern char _rodata_reserved_start, _rodata_reserved_end;
    uintptr_t va=(uintptr_t)source;
    if(size!=WILL_CODE_SIZE || SOC_MMU_PAGE_SIZE!=WILL_CODE_SIZE ||
       va%WILL_CODE_SIZE || va<(uintptr_t)&_rodata_reserved_start ||
       va>(uintptr_t)&_rodata_reserved_end ||
       size>(uintptr_t)&_rodata_reserved_end-va) return false;
    esp_paddr_t first,last; mmu_target_t ft,lt;
    if(esp_mmu_vaddr_to_paddr((void *)source,&first,&ft)!=ESP_OK ||
       esp_mmu_vaddr_to_paddr((void *)(va+size-1),&last,&lt)!=ESP_OK ||
       ft!=MMU_TARGET_FLASH0||lt!=MMU_TARGET_FLASH0||
       first%WILL_CODE_SIZE||last!=first+size-1) return false;
    const esp_partition_t *app=esp_ota_get_running_partition();
    if(!app||app->encrypted||first<app->address||first-app->address>app->size ||
       size>app->size-(first-app->address)) return false;
    *pa=first;
    return true;
}
static bool validate_local(void *ctx,const void *source,size_t size) {
    (void)ctx; unsigned pa;
    return local_phys(source,size,&pa);
}
static bool local_map(void *ctx,const void *source,size_t size,uintptr_t va) {
    (void)ctx; unsigned pa;
    return local_phys(source,size,&pa)&&fixed_alias(pa,va);
}
bool will_wcode_flash_explicit_backend(will_port_store_t *store,will_code_backend_t *out,unsigned mappings) {
    if(!mappings||mappings>32||SOC_MMU_PAGE_SIZE!=WILL_CODE_SIZE||
       !will_wcode_flash_backend(store,out)) return false;
    out->mappings=mappings; out->map_rx=explicit_cache_map; out->unmap=explicit_unmap;
    out->validate_local=validate_local; out->map_local_rx=local_map;
    return true;
}

#else
bool will_wcode_flash_explicit_backend(will_port_store_t *s,will_code_backend_t *b,unsigned n) { (void)s; (void)b; (void)n; return false; }
#endif
