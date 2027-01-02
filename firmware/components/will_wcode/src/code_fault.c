#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/csr.h"
#include "riscv/rvruntime-frames.h"
#include "sdkconfig.h"
#include "willos/wcode/fault.h"
#include "willos/flow_trace.h"
#include "loader_policy.h"
#include "willos/wcode/mapping.h"
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_idf_version.h"
#ifdef CONFIG_WILL_CODE_TRAP
#include "hal/mmu_ll.h"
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
static unsigned scope_guard_faults;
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
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
extern bool will_data_scope_accepts_code_here(void);
#endif
bool IRAM_ATTR will_wcode_execution_active_here(void) {
    unsigned state=phase;
    return (state==ACTIVE || state==LOAD || state==RETRY) &&
           worker==xTaskGetCurrentTaskHandle();
}
bool will_wcode_scope_idle(void) { return phase==IDLE; }
bool IRAM_ATTR will_wcode_data_fault_allowed_here(void) {
    unsigned state=phase;
    return !((state==LOAD || state==RETRY) && worker==xTaskGetCurrentTaskHandle());
}
static bool data_scope_allows_code(void) {
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return will_data_scope_accepts_code_here();
#else
    return true;
#endif
}
static RvExcFrame saved;
#ifdef WILL_FLOW_TRACE
static uint32_t flow_code_id;
#endif
static jmp_buf unwind;
static will_status_t error;
static uintptr_t held[LIMIT];
static unsigned count;
static void release_execution_pins(void) {
    while (count)
        if (will_wcode_release_page(space,held[--count])!=WILL_OK)
            abort(); /* returning with an inconsistent mapping is unsafe */
}
#ifdef CONFIG_WILL_CODE_TRAP
#include "trap_page.inc"
static struct {
    will_port_store_t store;
    unsigned offset,bytes;
    bool allow_erase,index_format,lru,read_only;
    will_code_footer_storage_stats_t stats;
} footer_store;
#ifdef WILL_SCOPE_COLD_BENCH
/* Test-only hard mutating budget, never reset by a second open. */
static unsigned scope_cold_program_attempted;
static bool scope_cold_opened;
#endif
static bool footer_span(unsigned a,size_t n) {
    return footer_store.store.partition && n && a<footer_store.bytes && n<=footer_store.bytes-a;
}
static bool footer_partition_read(void *ctx,unsigned a,void *dst,size_t n) {
    (void)ctx;
    if(!footer_span(a,n))return false;
    uint64_t start=esp_timer_get_time();
    bool ok=will_port_store_read(&footer_store.store,footer_store.offset+a,dst,n)==ESP_OK;
    uint64_t elapsed=esp_timer_get_time()-start;footer_store.stats.read_us+=elapsed;
    if(elapsed>footer_store.stats.max_io_us)footer_store.stats.max_io_us=elapsed;
    return ok;
}
static bool footer_partition_write(void *ctx,unsigned a,const void *src,size_t n) {
    (void)ctx;
    if(footer_store.read_only||!footer_span(a,n)||a%4||n%4)return false;
#ifdef WILL_SCOPE_COLD_BENCH
#ifndef WILL_SCOPE_COLD_REQUESTER
    return false;
#else
    if (!scope_cold_opened || footer_store.store.partition->address!=0x600000u ||
        footer_store.store.partition->size!=0x100000u || footer_store.offset!=0 ||
        a>=0x8000u || n>0x8000u-a || scope_cold_program_attempted>32768u ||
        n>32768u-scope_cold_program_attempted) return false;
    scope_cold_program_attempted+=(unsigned)n;
#endif
#endif
    while(n) {
        size_t chunk=n>8192?8192:n;
        footer_store.stats.program_calls++;footer_store.stats.program_bytes+=(unsigned)chunk;
        uint64_t start=esp_timer_get_time();
        bool ok=will_port_store_write(&footer_store.store,footer_store.offset+a,src,chunk)==ESP_OK;
        uint64_t elapsed=esp_timer_get_time()-start;footer_store.stats.program_us+=elapsed;
        if(elapsed>footer_store.stats.max_io_us)footer_store.stats.max_io_us=elapsed;
        if(!ok)return false;
        a+=(unsigned)chunk;src=(const uint8_t*)src+chunk;n-=chunk;
    }
    return true;
}
static bool footer_partition_erase(void *ctx,unsigned a,size_t n) {
    (void)ctx;
    footer_store.stats.erase_calls++;
#ifdef WILL_SCOPE_COLD_BENCH
    return false; /* No erase is authorized on either board. */
#endif
    bool shape=footer_store.index_format&&a<WILL_CODE_INDEX_BYTES ?
        (a%8192u==0&&n==8192u) : (a%WILL_CODE_SIZE==0&&n==WILL_CODE_SIZE);
    if(footer_store.read_only||!footer_store.allow_erase||!footer_span(a,n)||!shape)return false;
    footer_store.stats.erase_sectors+=(unsigned)n/4096;
    uint64_t start=esp_timer_get_time();
    bool ok=will_port_store_erase(&footer_store.store,footer_store.offset+a,n)==ESP_OK;
    uint64_t elapsed=esp_timer_get_time()-start;footer_store.stats.erase_us+=elapsed;
    if(elapsed>footer_store.stats.max_io_us)footer_store.stats.max_io_us=elapsed;
    return ok;
}
static bool map_footer_rx(void *ctx,unsigned a,uintptr_t va) {
    (void)ctx;
    return (!footer_store.index_format||a>=WILL_CODE_INDEX_BYTES)&&
           a%WILL_CODE_SIZE==0&&footer_span(a,WILL_CODE_SIZE)&&
           replace_alias(va,footer_store.store.partition->address+footer_store.offset+a);
}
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
                                  const will_wcode_loader_config_t *config,bool allow_guard_init) {
#ifdef WILL_SCOPE_COLD_BENCH
    (void)m;(void)config;(void)allow_guard_init;
    return WILL_ERR_INVALID; /* No legacy/default cache, no guard initialization. */
#endif

#ifndef CONFIG_WILL_CODE_TRAP
    (void)allow_guard_init;
#endif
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
    if (!space || !init_aliases(allow_guard_init)) {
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
#ifdef CONFIG_WILL_CODE_TRAP
static will_status_t start_bound_partition(const will_code_manifest_t *,
    const will_wcode_loader_config_t *,const char *,unsigned,unsigned,bool,bool,
    const will_code_footer_manifest_t *,bool);
#endif
static will_status_t configured_index(const will_code_manifest_t *m,
                                      const will_wcode_loader_config_t *c) {
    unsigned idle=IDLE;
    if(!atomic_compare_exchange_strong(&phase,&idle,CLAIMED))return WILL_ERR_BUSY;
    will_status_t rc=start_loader(m,c,true);
    phase=IDLE;return rc;
}
#if defined(CONFIG_WILL_WCODE_FOOTER_CACHE) && defined(CONFIG_WILL_CODE_TRAP)
static will_status_t configured_footer(const will_code_manifest_t *m,
                                        const will_wcode_loader_config_t *c) {
    /* Policy verified the wrapper before looking up its dedicated partition.
     * Open independently authenticates the borrowed manifest boundary. */
    will_wcode_loader_config_t selected=*c;
    selected.io=(will_code_write_options_t){0};
    selected.async_pull=(will_code_pull_async_t){0};
#ifdef CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN
    selected.footer_lazy_blank_scan=true;
#endif
    return start_bound_partition(m,&selected,"will_code_footer",0,
        WILL_CODE_FOOTER_SLOTS,true,false,c->footer_manifest,true);
}
#endif
will_status_t will_wcode_start_configured(const will_code_manifest_t *m,
                                          const will_wcode_loader_config_t *c) {
    if (!c || c->footer_read_only || (!!c->async_pull.begin != !!c->async_pull.finish) ||
        ((c->io.write_quantum | c->io.bounce_bytes) & 3u) ||
        c->io.write_quantum > 8192 || c->io.bounce_bytes > 1024)
        return WILL_ERR_INVALID;
#if defined(CONFIG_WILL_WCODE_FOOTER_CACHE) && defined(CONFIG_WILL_CODE_TRAP)
    will_code_choice_t choice;
    will_status_t rc=will_wcode_choose_loader(m,c,configured_footer,configured_index,&choice);
    if(choice==WILL_CODE_CHOICE_FOOTER)puts("WCODE Footer v3 dedicated cache active");
    else if(choice!=WILL_CODE_CHOICE_NONE)
        printf("WCODE footer fallback=index reason=%s\n",
            choice==WILL_CODE_CHOICE_LEGACY?"legacy manifest":
            choice==WILL_CODE_CHOICE_MISSING?"partition missing":"old index magic");
    return rc;
#else
    return configured_index(m,c);
#endif
}
#ifdef CONFIG_WILL_CODE_TRAP
static will_status_t start_bound_partition(const will_code_manifest_t *m,
        const will_wcode_loader_config_t *c,const char *label,unsigned offset,
        unsigned slots,bool allow_erase,bool index_format,const will_code_footer_manifest_t *footer_manifest,
        bool allow_guard_init) {
    if(WILL_CODE_SIZE!=16384 || !label || !c || !slots ||
        slots>(footer_manifest?WILL_CODE_FOOTER_SLOTS:WILL_CODE_SLOTS) ||
        (footer_manifest&&(index_format||footer_manifest->manifest!=m)) ||
        offset%WILL_CODE_SIZE || c->async_pull.begin || c->async_pull.finish || c->io.preerase ||
        (c->footer_read_only&&(!footer_manifest||c->pull||c->whole_pull||allow_guard_init)) ||
        (!index_format&&(c->io.write_quantum||c->io.bounce_bytes)) ||
        (index_format&&(slots<2||(c->io.write_quantum&3u)||c->io.write_quantum>8192||
                        (c->io.bounce_bytes&3u)||c->io.bounce_bytes>1024)))return WILL_ERR_INVALID;
    bool allowed=footer_manifest&&!index_format&&!strcmp(label,"will_code_footer")&&
       offset==0&&slots==WILL_CODE_FOOTER_SLOTS&&allow_erase;
#ifdef WILL_FOOTER_SCRATCH_FIXTURE
    /* This exceptional range is compiled only into the approved experiment,
     * not normal firmware. No writes outside it and no erase. */
    allowed=allowed||(!footer_manifest&&!index_format&&!strcmp(label,"will_code16")&&offset==0x40000&&slots==4&&!allow_erase);
#endif
#ifdef WILL_KERNEL_CODE_BENCH
    /* Four disjoint, explicitly reviewed blank scratch extents. No access
     * to existing production central index or previously tested slots. */
    if(!strcmp(label,"will_code16")) {
        allowed=allowed||(!footer_manifest&&index_format&&allow_erase&&slots==3&&
              (offset==0x50000||offset==0x74000))||
            (!footer_manifest&&!index_format&&!allow_erase&&slots==2&&(offset==0x6c000||offset==0x90000));
    }
#endif
#ifdef WILL_P2_FOOTER_BENCH
    allowed=allowed||(!footer_manifest&&index_format&&allow_erase&&
            !strcmp(label,"will_p2_index")&&offset==0&&slots==WILL_CODE_SLOTS)||
        (footer_manifest&&!index_format&&allow_erase&&!strcmp(label,"will_p2_footer")&&
            offset==0&&slots==WILL_CODE_FOOTER_SLOTS);
#endif
#ifdef WILL_SCOPE_COLD_BENCH
#ifndef WILL_SCOPE_COLD_REQUESTER
    return WILL_ERR_INVALID; /* Provider serves only image blobs in App. */
#else
    if(scope_cold_opened||!footer_manifest||index_format||offset||
       slots!=WILL_CODE_FOOTER_SLOTS||allow_guard_init||
       strcmp(label,"will_scope_cold"))return WILL_ERR_INVALID;
    allowed=true;allow_erase=false;
#endif
#endif
    if(!allowed||(allow_guard_init&&(!footer_manifest||strcmp(label,"will_code_footer"))))return WILL_ERR_INVALID;
    unsigned idle=IDLE;
    if(!atomic_compare_exchange_strong(&phase,&idle,CLAIMED))return WILL_ERR_BUSY;
    will_status_t rc=WILL_ERR_BUSY;
    if(!space) {
        will_port_store_t bound={0};
        esp_err_t opened=will_port_store_open(label,&bound);
        rc=opened==ESP_ERR_NOT_FOUND?WILL_ERR_NOT_FOUND:WILL_ERR_IO;
        if(opened==ESP_OK) {
            const esp_partition_t *p=bound.partition;
            unsigned bytes=slots*WILL_CODE_SIZE+(index_format?WILL_CODE_INDEX_BYTES:0);
            bool exact=true;
#if defined(WILL_FOOTER_SCRATCH_FIXTURE)||defined(WILL_KERNEL_CODE_BENCH)
            if(!strcmp(label,"will_code16"))
                exact=p&&p->address==0x400000&&p->size==0x100000;
#endif
            if(footer_manifest)exact=exact&&p&&p->size==1048576;
#ifdef WILL_SCOPE_COLD_BENCH
            exact=exact&&p&&p->address==0x600000u&&p->size==0x100000u;
#endif
#ifdef WILL_P2_FOOTER_BENCH
            if(!strcmp(label,"will_p2_index"))exact=p&&p->address==0x600000&&p->size==1048576;
            if(!strcmp(label,"will_p2_footer"))exact=p&&p->address==0x700000&&p->size==1048576;
#endif
            if(exact&&p&&!p->encrypted&&!p->readonly&&p->erase_size==4096&&
                p->address%WILL_CODE_SIZE==0&&offset<=p->size&&bytes<=p->size-offset&&
                p->address<=UINT32_MAX-offset&&p->address+offset<=UINT32_MAX-bytes) {
                unsigned base=p->address+offset;
                if(!(base<=WILL_CODE_TRAP_PA&&WILL_CODE_TRAP_PA-base<bytes)) {
#ifdef WILL_SCOPE_COLD_BENCH
                    scope_cold_opened=true;
#endif
                    memset(&footer_store,0,sizeof footer_store);
                    footer_store.store=bound;footer_store.offset=offset;
                    footer_store.bytes=bytes;footer_store.allow_erase=allow_erase;footer_store.index_format=index_format;footer_store.lru=footer_manifest!=NULL;footer_store.read_only=c->footer_read_only;
                    will_code_backend_t backend={.ctx=&footer_store,.read=footer_partition_read,
                        .write=footer_partition_write,.erase=footer_partition_erase,
                        .map_rx=map_footer_rx,.unmap=unmap,.mappings=LIMIT};
                    rc=WILL_ERR_IO;
#if defined(WILL_FOOTER_SCRATCH_FIXTURE)||defined(WILL_KERNEL_CODE_BENCH)||defined(WILL_P2_FOOTER_BENCH)
                    if(!footer_manifest)
                        space=index_format?will_wcode_open_index_region(m,backend,slots):
                                           will_wcode_open_footer(m,backend,slots);
                    else
#endif
                    space=c->footer_lazy_blank_scan?
                        will_wcode_open_footer_lru_lazy(footer_manifest,backend,slots,&rc):
                        will_wcode_open_footer_lru(footer_manifest,backend,slots,&rc);
                    if(space){rc=WILL_ERR_IO;}
                    if(space&&will_wcode_configure_io(space,&c->io)==WILL_OK&&init_aliases(allow_guard_init)) {
                        directory=m;loader=*c;background_us=0;source=c->ctx;ready=true;rc=WILL_OK;
                    } else {
                        if(space){will_wcode_close(space);space=NULL;}
                        memset(&footer_store,0,sizeof footer_store);
                    }
                }
            }
        }
    }
    phase=IDLE;return rc;
}
will_status_t will_wcode_start_footer_partition(const will_code_manifest_t *m,
        const will_wcode_loader_config_t *c,const char *label,unsigned offset,
        unsigned slots,bool allow_erase) {
#if defined(WILL_FOOTER_SCRATCH_FIXTURE)||defined(WILL_KERNEL_CODE_BENCH)
    return start_bound_partition(m,c,label,offset,slots,allow_erase,false,NULL,false);
#else
    /* ABI retained; production never authorized this old scratch API. */
    (void)m;(void)c;(void)label;(void)offset;(void)slots;(void)allow_erase;
    return WILL_ERR_INVALID;
#endif
}
will_status_t will_wcode_start_index_partition(const will_code_manifest_t *m,
        const will_wcode_loader_config_t *c,const char *label,unsigned offset,unsigned slots) {
#if defined(WILL_KERNEL_CODE_BENCH)||defined(WILL_P2_FOOTER_BENCH)
    return start_bound_partition(m,c,label,offset,slots,true,true,NULL,false);
#else
    (void)m;(void)c;(void)label;(void)offset;(void)slots;
    return WILL_ERR_INVALID;
#endif
}
will_status_t will_wcode_start_footer_lru_partition(const will_code_footer_manifest_t *f,
        const will_wcode_loader_config_t *c,const char *label) {
    if(!f||!c||!will_wcode_footer_manifest_valid(f))return WILL_ERR_INVALID;
    return start_bound_partition(f->manifest,c,label,0,WILL_CODE_FOOTER_SLOTS,true,false,f,false);
}
will_status_t will_wcode_footer_evict_cached_page(uint32_t id) {
    unsigned idle=IDLE;
    if(!atomic_compare_exchange_strong(&phase,&idle,CLAIMED))return WILL_ERR_BUSY;
    will_status_t rc=space&&footer_store.lru&&!footer_store.read_only?will_wcode_evict_page(space,id):WILL_ERR_UNSUPPORTED;
    phase=IDLE;return rc;
}
will_status_t will_wcode_footer_reclaim_prior(const will_code_footer_manifest_t *prior,unsigned slot) {
    unsigned idle=IDLE;
    if(!atomic_compare_exchange_strong(&phase,&idle,CLAIMED))return WILL_ERR_BUSY;
    will_status_t rc=space&&footer_store.lru&&!footer_store.read_only?will_wcode_footer_reclaim_old(space,prior,slot):WILL_ERR_UNSUPPORTED;
    phase=IDLE;return rc;
}
bool will_wcode_footer_storage_stats(will_code_footer_storage_stats_t *out) {
    if(!out)return false;
    unsigned idle=IDLE;
    if(!atomic_compare_exchange_strong(&phase,&idle,CLAIMED))return false;
    bool ok=space&&footer_store.store.partition;
    if(ok)*out=footer_store.stats;
    phase=IDLE;return ok;
}
#endif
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
        memset(&footer_store,0,sizeof footer_store);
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
#ifdef CONFIG_WILL_CODE_TRAP
    /* Task context only, one increment for a real guard exception. */
    ++scope_guard_faults;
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
    WFT_EVENT(WFT_CODE_QUEUE,0,0,0,flow_code_id,(uint32_t)((pc-WILL_CODE_BASE)/WILL_CODE_SIZE),0);
    error = will_wcode_acquire_lazy(space, pc, &loader);
    WFT_EVENT(WFT_CODE_READY,0,0,0,flow_code_id,(uint32_t)((pc-WILL_CODE_BASE)/WILL_CODE_SIZE),error);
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
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
extern void will_data_exception(void *);
void will_code_abandon_nested(void) {
    if (phase != ACTIVE || worker != xTaskGetCurrentTaskHandle())
        return;
    /* Data scope is the registered outer frame. We are no longer executing
     * any remote-page PC: the local data-fault trampoline will unwind past
     * the inner code invocation. No new code scope before releasing pins. */
    phase = CLAIMED;
    release_execution_pins();
#ifdef CONFIG_WILL_CODE_TRAP
    previous_entry = 0;
#endif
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
#ifdef WILL_FLOW_TRACE
            flow_code_id=will_ft_next_fault();
            WFT_FAULT(WFT_CODE_ENTER,(uint8_t)f->mcause,0,0,flow_code_id,offset/WILL_CODE_SIZE,0);
#endif
            phase = LOAD;
            f->mepc = (long)resume_gate;
            return;
        }
        if (state == RETRY && f->mcause == 11 &&
            f->mepc == (long)will_code_return && f->sp == saved.sp) {
            *f = saved;
            WFT_FAULT(WFT_CODE_RESUME,11,0,0,flow_code_id,(uint32_t)(((uintptr_t)saved.mepc-WILL_CODE_BASE)/WILL_CODE_SIZE),0);
            phase = ACTIVE;
            return;
        }
    }
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    will_data_exception(ptr);
#else
    __real_xt_unhandled_exception(ptr);
#endif
}
static will_status_t execute(bool dynamic, uint32_t id, uint32_t v, uintptr_t a,
                             uintptr_t b, uintptr_t c, uint32_t *out,
                             const will_code_manifest_t *expected,
                             uint32_t expected_abi,
                             will_wcode_stub_body_t body, void *ctx) {
    unsigned idle = IDLE;
    if ((!out && !body) || xPortInIsrContext() || !xPortCanYield() ||
        !esp_ptr_internal(&idle))
        return WILL_ERR_INVALID;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    if (!data_scope_allows_code()) {
        phase=IDLE;
        return WILL_ERR_BUSY;
    }
    uintptr_t pc;
    will_status_t rc = !ready ? WILL_ERR_OFFLINE
                       : expected && expected != directory
                           ? WILL_ERR_STALE
                           : will_wcode_resolve(directory, id, v, &pc);
    if (!rc && loader.scope_allowed && !loader.scope_allowed(loader.ctx))
        rc = WILL_ERR_INVALID;
    if (!rc && expected_abi) {
        const will_code_page_t *entry = will_wcode_lookup(directory, pc);
        if (!entry || entry->unit.abi != expected_abi)
            rc = WILL_ERR_STALE;
    }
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
    scope_guard_faults = 0;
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
    release_execution_pins();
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
    return execute(false, id, v, a, b, c, out, NULL, 0, NULL, NULL);
}
will_status_t will_wcode_controlled_call(const will_code_manifest_t *m,
                                         uint32_t id, uint32_t version,
                                         will_wcode_stub_body_t body,
                                         void *ctx) {
    if (!m || !body)
        return WILL_ERR_INVALID;
    return execute(false, id, version, 0, 0, 0, NULL, m, 0, body, ctx);
}
#ifdef CONFIG_WILL_CODE_TRAP
will_status_t will_wcode_execute_scope(const will_code_manifest_t *m,
        uint32_t id, uint32_t version, uint32_t abi,
        will_wcode_stub_body_t body, void *ctx) {
    if (!m || !body || !abi)
        return WILL_ERR_INVALID;
    if (xPortInIsrContext() || !xPortCanYield())
        return WILL_ERR_INVALID;
    if (WILL_CODE_SIZE != 16384 || mmu_ll_get_page_size(0) != MMU_PAGE_16KB)
        return WILL_ERR_UNSUPPORTED;
    return execute(false, id, version, 0, 0, 0, NULL, m, abi, body, ctx);
}
bool will_wcode_scope_snapshot(will_code_stats_t *paging,
                              unsigned *hardware_faults) {
    if (!paging || !hardware_faults || xPortInIsrContext() ||
        phase != ACTIVE || worker != xTaskGetCurrentTaskHandle())
        return false;
    *paging = will_wcode_stats(space);
    *hardware_faults = scope_guard_faults;
    return true;
}
will_status_t will_wcode_run_replaceable(uint32_t id, uint32_t v, uintptr_t a,
                                         uintptr_t b, uintptr_t c,
                                         uint32_t *out) {
    return execute(true, id, v, a, b, c, out, NULL, 0, NULL, NULL);
}
#endif
#ifdef CONFIG_WILL_CODE_TRAP_PROBE
will_status_t will_wcode_probe_trap(uintptr_t pc) {
    unsigned idle = IDLE;
    if (!ready || (pc & 1) || pc - WILL_CODE_BASE >= 32 * WILL_CODE_SIZE ||
        xPortInIsrContext() || !xPortCanYield() || !esp_ptr_internal(&idle))
        return WILL_ERR_INVALID;
    if (!atomic_compare_exchange_strong(&phase, &idle, CLAIMED))
        return WILL_ERR_BUSY;
    if (!data_scope_allows_code()) {
        phase=IDLE;
        return WILL_ERR_BUSY;
    }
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
