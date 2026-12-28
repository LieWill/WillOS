#include "runtime_probe.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/mapping.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_flash.h"
#include "willos/telemetry/snapshot.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { BASE = 0x10000000, SIZE = 4096, N = 200, PAGE = 32, FLAG = 33 };
static const will_mem_ref_t ref = {BASE + PAGE * SIZE, 1};
static const will_code_page_t image = {
    .unit = {.id = 7, .version = 1, .abi = 1, .provider = 2,
             .logical_address = WILL_CODE_BASE, .byte_size = WILL_CODE_SIZE,
             .sha256 = {0xbf, 0x60, 0x7c, 0x3e, 0xe0, 0x1e, 0x4b, 0x10, 0x4d, 0x3d, 0x30, 0x55, 0x25, 0x90, 0x6d, 0x80, 0x55, 0x3e, 0x69, 0x6f, 0xa6, 0xca, 0x43, 0xeb, 0xec, 0x1f, 0x2c, 0x97, 0xf2, 0x88, 0x2c, 0x80}},
};
static const will_code_manifest_t manifest = {.pages = &image, .count = 1};
static uint8_t buf[SIZE];
static will_runtime_t *rt;
static unsigned id, fetches, moves, rounds = N;
static bool pending, finished, launched;
static atomic_int loaded;
static int64_t sent;
static will_mem_ref_t allocated;
static unsigned allocated_count;
static uint64_t start, last_diag;
static will_wcp_stats_t baseline, txn;
enum { TRACE_SLOTS = 512 };
static will_wdsm_trace_t *traces;
static unsigned trace_count;
static void trace_collect(void) {
    if (!traces) return;
    will_wdsm_trace_t tmp[WILL_WDSM_TRACE_CAPACITY];
    size_t n = will_wdsm_trace_read(will_runtime_memory(rt), tmp, WILL_WDSM_TRACE_CAPACITY);
    for (size_t i=0; i<n; ++i) {
        unsigned j = (tmp[i].sequence + tmp[i].page) % TRACE_SLOTS;
        while (traces[j].valid && (traces[j].sequence != tmp[i].sequence || traces[j].page != tmp[i].page))
            j = (j + 1) % TRACE_SLOTS;
        if (!traces[j].valid) ++trace_count;
        traces[j] = tmp[i];
    }
}
static int64_t timings[100];
static unsigned records;
#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
/* Atomics bridge only benchmark phase notifications between loader and owner.
 * WDSM calls and their buffers remain confined to the owner. */
static atomic_uint mixed_requested, mixed_completed;
static atomic_bool mixed_loader_active;
static atomic_int mixed_error;
static unsigned mixed_phase, mixed_stage, mixed_provider;
static bool mixed_pending, mixed_overlap;
static int64_t mixed_sent;
static will_wcp_stats_t mixed_stats;
#endif

#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
/* Bench-only provider instrumentation: start/end are on the owner and use its
 * own clock. Includes accepted first through accepted last request, not final
 * return frames/ACK or idle inter-round time. Never log in radio callbacks. */
enum { PROVIDER_ROUNDS=10 };
typedef struct {
    uint64_t tx, rx, retry, fragments, fast, busy, dropped, macfail, q0, q1, q2, commits;
    uint64_t start_ms, end_ms, owner_calls, owner_gap_lifetime_ms;
    unsigned pulls, bytes, expected_offset, valid;
    unsigned internal_min, internal_largest_end, psram_min;
} provider_row_t;
static provider_row_t *provider_rows;
static will_telemetry_extended_t *provider_base;
static unsigned provider_count, provider_overflow;
static void provider_seen(void *ctx, uint8_t peer, const will_code_page_t *page,
                          unsigned offset, unsigned bytes) {
    (void)ctx;
    if (!provider_rows || !provider_base || id!=2 || peer!=1 ||
        !page || page->unit.id!=image.unit.id) return;
    if (provider_count>=PROVIDER_ROUNDS) { ++provider_overflow; return; }
    provider_row_t *d=&provider_rows[provider_count];
    if (!offset && !d->pulls) {
        if (!will_telemetry_sample_extended(rt, provider_base)) return;
        d->start_ms=provider_base->owner_time_ms;
        d->valid=1;
    }
    if (offset!=d->expected_offset) d->valid=0;
    ++d->pulls; d->bytes+=bytes; d->expected_offset=offset+bytes;
    if (offset+bytes==WILL_CODE_SIZE) {
        will_telemetry_extended_t after;
        if (!will_telemetry_sample_extended(rt,&after)) d->valid=0;
        else {
#define D(member) (after.net.member-provider_base->net.member)
            d->tx=D(tx_frames);d->rx=D(rx_frames);d->retry=D(retries);
            d->fragments=D(fragment_retries);d->fast=D(fast_retries);
            d->busy=D(busy_windows);d->dropped=D(rx_dropped);d->macfail=D(mac_failed);
            d->q0=D(queue_wait_ms[0]);d->q1=D(queue_wait_ms[1]);d->q2=D(queue_wait_ms[2]);
#undef D
            d->end_ms=after.owner_time_ms;
            d->owner_calls=after.owner.calls-provider_base->owner.calls;
            d->owner_gap_lifetime_ms=after.owner.max_gap_ms;
            d->commits=after.base.commit_us-provider_base->base.commit_us;
            d->internal_min=heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
            d->internal_largest_end=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
            d->psram_min=heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
        }
        ++provider_count;
    }
}
static void provider_dump(void) {
    for (unsigned i=0;i<provider_count;i++) {
        provider_row_t *d=&provider_rows[i];
        printf("will_perf_v1,provider_window,role=%u,ordinal=%u,iteration=%u,mode=%u,"
               "valid=%u,pulls=%u,bytes=%u,local_elapsed_ms=%llu,tx=%llu,rx=%llu,retries=%llu,fragment_retries=%llu,fast_retries=%llu,"
               "busy=%llu,rx_dropped=%llu,mac_failed=%llu,q0=%llu,q1=%llu,q2=%llu,owner_calls=%llu,owner_gap_lifetime_ms=%llu,"
               "commit_us=%llu,min_internal=%u,largest_internal_end=%u,min_psram=%u\n",
               id,i,i/2,(i/2+i%2)&1u,d->valid,d->pulls,d->bytes,
               (unsigned long long)(d->end_ms>=d->start_ms?d->end_ms-d->start_ms:0),
               (unsigned long long)d->tx,(unsigned long long)d->rx,(unsigned long long)d->retry,
               (unsigned long long)d->fragments,(unsigned long long)d->fast,(unsigned long long)d->busy,
               (unsigned long long)d->dropped,(unsigned long long)d->macfail,(unsigned long long)d->q0,
               (unsigned long long)d->q1,(unsigned long long)d->q2,(unsigned long long)d->owner_calls,
               (unsigned long long)d->owner_gap_lifetime_ms,(unsigned long long)d->commits,
               d->internal_min,d->internal_largest_end,d->psram_min);
    }
    if (id==2) printf("will_perf_v1,provider_result,role=%u,records=%u,overflow=%u\n",id,provider_count,provider_overflow);
}
#endif

static void finish(int reason) {
    if (finished) return;
    finished = true;
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
    provider_dump();
#endif
    trace_collect();
    for (unsigned i=0; i<TRACE_SLOTS; ++i) {
        if (!traces) break;
        will_wdsm_trace_t *t=&traces[i];
        if (!t->valid) continue;
        printf("perf,trace,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu\n", id, (unsigned)t->sequence, (unsigned)t->page, (unsigned)t->valid,
            (unsigned long long)t->at_ms[0], (unsigned long long)t->at_ms[1], (unsigned long long)t->at_ms[2],
            (unsigned long long)t->at_ms[3], (unsigned long long)t->at_ms[4]);
    }
    will_wcp_stats_t s;
    will_wcp_stats(will_runtime_transport(rt), &s);
    printf("perf,result,%u,%s,reason=%d,tx=%llu,rx=%llu,retries=%llu,mac_failed=%llu,min_internal=%u,min_psram=%u,largest_internal=%u,largest_psram=%u,stack=%u\n",
           id, reason ? "FAIL" : "PASS", reason,
           (unsigned long long)(s.tx_frames - baseline.tx_frames),
           (unsigned long long)(s.rx_frames - baseline.rx_frames),
           (unsigned long long)(s.retries - baseline.retries),
           (unsigned long long)(s.mac_failed - baseline.mac_failed),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static bool map_rx(void *ctx, unsigned offset, uintptr_t va) {
    will_port_store_t *store = ctx;
    void *ptr = NULL;
    unsigned pa = store->partition->address + offset;
    if (va != WILL_CODE_BASE || esp_mmu_map_virt(va, pa, WILL_CODE_SIZE,
            MMU_TARGET_FLASH0, MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ, 0, &ptr) != ESP_OK)
        return false;
    esp_paddr_t actual;
    mmu_target_t target;
    if ((uintptr_t)ptr != va ||
        esp_mmu_vaddr_to_paddr(ptr, &actual, &target) != ESP_OK ||
        actual != pa || target != MMU_TARGET_FLASH0) {
        ESP_ERROR_CHECK(esp_mmu_unmap(ptr));
        return false;
    }
    asm volatile("fence iorw,iorw; fence.i" ::: "memory");
    return true;
}

static bool unmap(void *ctx, uintptr_t va) {
    (void)ctx;
    return esp_mmu_unmap((void *)va) == ESP_OK;
}

static unsigned pulls;
static int64_t radio_us, radio_wait_us, request_started;
static will_status_t pull(void *ctx, const will_code_page_t *page, unsigned off,
                          void *out, unsigned n) {
    int64_t t = esp_timer_get_time();
    will_status_t rc = will_runtime_page_pull(ctx, page, off, out, n);
    int64_t elapsed = esp_timer_get_time() - t;
    radio_us += elapsed;
    radio_wait_us += elapsed;
    ++pulls;
    return rc;
}

static will_status_t pull_begin(void *ctx, const will_code_page_t *page,
                                unsigned off, void *out, unsigned n) {
    request_started = esp_timer_get_time();
    will_status_t rc = will_runtime_page_pull_async.begin(ctx, page, off, out, n);
    radio_wait_us += esp_timer_get_time() - request_started;
    ++pulls;
    return rc;
}
static will_status_t pull_finish(void *ctx) {
    int64_t t = esp_timer_get_time();
    will_status_t rc = will_runtime_page_pull_async.finish(ctx);
    int64_t end = esp_timer_get_time();
    radio_wait_us += end - t;
    radio_us += end - request_started;
    return rc;
}
static const will_code_pull_async_t bench_async = {
    .begin = pull_begin, .finish = pull_finish,
};
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
/* Snapshot counters on their owner task, not from the separate loader.
 * Excluded from the measured acquire interval. */
typedef struct {
    will_telemetry_extended_t extended;
    will_runtime_background_t pressure;
    bool idle;
    StaticSemaphore_t storage;
    SemaphoreHandle_t done;
    bool valid;
} sample_t;
static void sample_net(will_runtime_t *r, void *ctx) {
    sample_t *s = ctx;
    if (r) {
        s->valid = will_telemetry_sample_extended(r, &s->extended);
        s->idle = will_runtime_background_sample(r, &s->pressure);
    }
    xSemaphoreGive(s->done);
}
static bool net_snapshot(sample_t *s) {
    s->valid = false;
    s->done = xSemaphoreCreateBinaryStatic(&s->storage);
    if (!s->done) return false;
    bool posted = will_runtime_post(rt, sample_net, s) == WILL_OK;
    if (posted) while (xSemaphoreTake(s->done, portMAX_DELAY) != pdTRUE) {}
    vSemaphoreDelete(s->done);
    return posted && s->valid;
}
#endif

#if defined(CONFIG_WILL_TEST_FLASH_AB) || defined(CONFIG_WILL_TEST_WCODE_IO_AB)
static void io_stats(const char *tag, unsigned iteration, unsigned quantum, unsigned bounce,
                     const will_code_stats_t *s, int64_t wall, int64_t prepare) {
    printf("will_flash_v1,%s,iteration=%u,role=%u,quantum=%u,bounce=%u,wall_us=%lld,prepare_us=%lld,"
           "program_calls=%llu,program_bytes=%llu,program_us=%llu,internal_bytes=%llu,external_bytes=%llu,unknown_bytes=%llu,bounce_bytes=%llu,bounce_fallbacks=%llu,"
           "erase_calls=%llu,erase_us=%llu,preerase_units=%llu,preerase_us=%llu,prepared=%llu,used=%llu,discarded=%llu,failed=%llu,verify_us=%llu,commit_us=%llu,"
           "min_internal=%u,largest_internal=%u,min_psram=%u,stack=%u\n",
           tag, iteration, id, quantum, bounce, (long long)wall, (long long)prepare,
           (unsigned long long)s->program_calls, (unsigned long long)s->program_bytes,
           (unsigned long long)s->program_us, (unsigned long long)s->program_internal_bytes,
           (unsigned long long)s->program_external_bytes, (unsigned long long)s->program_unknown_bytes,
           (unsigned long long)s->bounce_bytes, (unsigned long long)s->bounce_fallbacks,
           (unsigned long long)s->erases, (unsigned long long)s->erase_us,
           (unsigned long long)s->preerase_units, (unsigned long long)s->preerase_us,
           (unsigned long long)s->preerase_prepared, (unsigned long long)s->preerase_used,
           (unsigned long long)s->preerase_discarded, (unsigned long long)s->preerase_failed,
           (unsigned long long)s->verify_us, (unsigned long long)s->commit_us,
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
}
#endif
#ifdef CONFIG_WILL_TEST_FLASH_AB
/* Same trusted synthetic RV32 page and WCODE write path, no radio/runtime.
 * This probe only operates on the dedicated perf.csv partition; offset zero
 * is a RAM-only synthetic index for this offline experiment. Only the first
 * data slot (64KiB) is physically erased/programmed. No metadata-sector
 * wear or production index edits. Board/role 2 never writes or erases. */
typedef struct {
    will_code_backend_t physical;
    uint8_t *index;
} flash_ab_ctx_t;
static bool fab_range(unsigned off, size_t n, unsigned lo, unsigned hi) {
    return off >= lo && off <= hi && n <= hi-off;
}
static bool fab_read(void *opaque, unsigned off, void *p, size_t n) {
    flash_ab_ctx_t *c=opaque;
    if (fab_range(off,n,0,WILL_CODE_SIZE)) { memcpy(p,c->index+off,n); return true; }
    return fab_range(off,n,WILL_CODE_SIZE,2*WILL_CODE_SIZE) && c->physical.read(c->physical.ctx,off,p,n);
}
static bool fab_write(void *opaque, unsigned off, const void *p, size_t n) {
    flash_ab_ctx_t *c=opaque;
    if (fab_range(off,n,0,WILL_CODE_SIZE)) {
        const uint8_t *src=p;
        for (size_t i=0;i<n;++i) {
            if ((c->index[off+i] & src[i]) != src[i]) return false;
            c->index[off+i] &= src[i];
        }
        return true;
    }
    return fab_range(off,n,WILL_CODE_SIZE,2*WILL_CODE_SIZE) && c->physical.write(c->physical.ctx,off,p,n);
}
static bool fab_erase(void *opaque, unsigned off, size_t n) {
    flash_ab_ctx_t *c=opaque;
    if (fab_range(off,n,0,WILL_CODE_SIZE)) { memset(c->index+off,0xff,n); return true; }
    return fab_range(off,n,WILL_CODE_SIZE,2*WILL_CODE_SIZE) && c->physical.erase(c->physical.ctx,off,n);
}
static bool fab_map(void *opaque,unsigned off,uintptr_t va) {
    flash_ab_ctx_t *c=opaque;
    return off == WILL_CODE_SIZE && map_rx(c->physical.ctx,off,va);
}
static bool fab_unmap(void *opaque,uintptr_t va) {
    flash_ab_ctx_t *c=opaque; return unmap(c->physical.ctx,va);
}
static will_status_t local_code_pull(void *ctx, const will_code_page_t *page,
                                    unsigned off, void *out, unsigned n) {
    (void)ctx;
    if (page != &image || off > WILL_CODE_SIZE || n > WILL_CODE_SIZE - off)
        return WILL_ERR_INVALID;
    uint8_t *d = out;
    for (unsigned i = 0; i < n; ++i) {
        unsigned pos = off + i;
        uint32_t word = pos < 4 ? 0x00150513u : pos < 8 ? 0x00008067u : 0x00000013u;
        d[i] = (uint8_t)(word >> ((pos & 3u) * 8));
    }
    return WILL_OK;
}
static int flash_ab(void) {
    if (id != 1) { printf("will_flash_v1,skip,role=%u\n", id); return 0; }
    will_port_store_t store;
    will_code_backend_t io;
    if (!will_wcode_flash_backend(&store, &io) ||
        store.partition->address != 0x700000 || store.partition->size != 0x100000)
        return -10;
    flash_ab_ctx_t shim={.physical=io,.index=heap_caps_malloc(WILL_CODE_SIZE,MALLOC_CAP_SPIRAM)};
    if (!shim.index) return -28;
    io=(will_code_backend_t){.ctx=&shim,.read=fab_read,.write=fab_write,.erase=fab_erase,
                            .map_rx=fab_map,.unmap=fab_unmap,.mappings=1};
    uint32_t chip_id = 0;
    if (esp_flash_read_id(NULL, &chip_id) != ESP_OK) chip_id = 0;
#ifdef CONFIG_SPI_FLASH_WRITE_CHUNK_SIZE
    const unsigned driver_chunk = CONFIG_SPI_FLASH_WRITE_CHUNK_SIZE;
#else
    const unsigned driver_chunk = 0;
#endif
    printf("will_flash_v1,config,role=%u,flash_id=%u,driver_chunk=%u,index_ram_bytes=%u,slot_bytes=%u,batch=8184,rom_path_known=0\n",
           id, (unsigned)chip_id, driver_chunk, WILL_CODE_SIZE, WILL_CODE_SIZE);
    const unsigned quantum[] = {0, 4096, 4096,
#ifdef CONFIG_WILL_TEST_FLASH_AB_BOUNCE512
        4096,
#endif
    };
    const unsigned bounce[] = {0, 0, 1024,
#ifdef CONFIG_WILL_TEST_FLASH_AB_BOUNCE512
        512,
#endif
    };
    const char *names[] = {"baseline", "quantum", "bounce1024",
#ifdef CONFIG_WILL_TEST_FLASH_AB_BOUNCE512
        "bounce512",
#endif
    };
    for (unsigned i = 0; i < CONFIG_WILL_TEST_FLASH_AB_REPEATS; ++i) {
        for (unsigned j = 0; j < sizeof(quantum)/sizeof(quantum[0]); ++j) {
            unsigned mode = (i & 1) ? (unsigned)(sizeof(quantum)/sizeof(quantum[0])) - 1 - j : j;
            printf("will_flash_v1,start,iteration=%u,role=%u,mode=%u\n", i, id, mode);
            memset(shim.index,0xff,WILL_CODE_SIZE);
            will_code_space_t *space = will_wcode_open(&manifest, io);
            if (!space) { free(shim.index); return -11; }
            will_code_write_options_t options = {.write_quantum=quantum[mode], .bounce_bytes=bounce[mode]};
            int rc = will_wcode_configure_io(space, &options);
            int64_t t = esp_timer_get_time();
            if (!rc) rc = will_wcode_acquire_page(space, WILL_CODE_BASE, local_code_pull, NULL, 8184);
            int64_t elapsed = esp_timer_get_time() - t;
            will_code_stats_t stats = will_wcode_stats(space);
            io_stats(names[mode], i, quantum[mode], bounce[mode], &stats, elapsed, 0);
            if (!rc) {
                unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
                if (fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) rc = -13;
            }
            if (will_wcode_close(space) && !rc) rc = -19;
            if (rc || stats.program_bytes != WILL_CODE_SIZE || stats.downloads != 1 ||
                stats.bytes != WILL_CODE_SIZE) {
                free(shim.index);
                return rc ? rc : -14;
            }
        }
    }
    free(shim.index);
    return 0;
}
static void flash_ab_task(void *arg) {
    (void)arg;
    int reason=flash_ab();
    printf("perf,result,%u,%s,reason=%d\n",id,reason?"FAIL":"PASS",reason);
    vTaskDelete(NULL);
}
#endif

static int code_bench_once(unsigned iteration, bool pipeline, bool candidate) {
#ifndef CONFIG_WILL_TEST_WCODE_IO_AB
    (void)candidate;
#else
    printf("will_perf_v1,mode,role=%u,iteration=%u,candidate=%u\n", id, iteration, (unsigned)candidate);
#endif
    pulls = 0; radio_us = radio_wait_us = 0;
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
    printf("perf,code_mode,%s,iteration=%u\n", pipeline ? "pipeline" : "serial", iteration);
#else
    (void)iteration;
#endif
    will_port_store_t store;
    will_code_backend_t io;
    if (!will_wcode_flash_backend(&store, &io) ||
        store.partition->address != 0x700000 || store.partition->size != 0x100000)
        return -10;
#ifndef CONFIG_WILL_TEST_WCODE_IO_AB
    /* Keep the historical test fixture for legacy comparisons only. The
     * bounded IO A/B uses a normal durable eviction below, not 16 sector
     * erases on every cold sample. */
    if (!io.erase(io.ctx, 0, WILL_CODE_SIZE)) return -10;
#endif
    io.map_rx = map_rx;
    io.unmap = unmap;
    io.mappings = 1;
    unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
    for (unsigned pass = 0; pass < 2; ++pass) {
        int64_t t = esp_timer_get_time();
        will_code_space_t *space = will_wcode_open(&manifest, io);
        if (!space) return -11;
        int64_t opened = esp_timer_get_time();
#ifdef CONFIG_WILL_TEST_WCODE_IO_AB
        if (!pass) {
            int64_t invalidation_started = esp_timer_get_time();
            will_status_t evict = will_wcode_evict_page(space, image.unit.id);
            if (evict != WILL_OK && evict != WILL_ERR_NOT_FOUND) {
                will_wcode_close(space); return -30;
            }
            printf("will_perf_v1,index_invalidation,role=%u,iteration=%u,evicted=%u,metadata_erases=%u,us=%lld\n",
                id,iteration,evict == WILL_OK ? 1u : 0u,
                evict == WILL_OK ? 1u : 0u,
                (long long)(esp_timer_get_time()-invalidation_started));
        }
#endif
        unsigned batch = pass ? 4096 : will_runtime_page_pull_batch(rt, &image);
        if (!batch) { will_wcode_close(space); return -20; }
        int64_t load_start = opened;
#ifdef CONFIG_WILL_TEST_WCODE_IO_AB
        int64_t prepare_us = 0;
        will_code_write_options_t options = {0};
        if (!pass && candidate) {
            options.write_quantum = CONFIG_WILL_TEST_WCODE_AB_QUANTUM;
            options.bounce_bytes = CONFIG_WILL_TEST_WCODE_AB_BOUNCE;
#ifdef CONFIG_WILL_TEST_WCODE_AB_PREERASE
            /* Limit physical wear: only the final candidate of this role arrangement pre-erases. */
            options.preerase = iteration + 1 == CONFIG_WILL_TEST_WCODE_AB_PAIRS;
#endif
            if (will_wcode_configure_io(space, &options)) {
                will_wcode_close(space); return -26;
            }
            if (options.preerase) {
                int64_t prep = esp_timer_get_time();
                unsigned denied=0;
                for (unsigned step=0; step<16; ++step) {
                    sample_t gate={0};
                    if (!net_snapshot(&gate)) { denied=UINT32_MAX; break; }
                    if (!gate.idle) { denied=gate.pressure.reasons; break; }
                    if (will_wcode_preerase_step(space, true, gate.idle, !gate.idle) != WILL_OK) break;
                    if (will_wcode_stats(space).preerase_prepared) break;
                }
                prepare_us = esp_timer_get_time() - prep;
                printf("will_perf_v1,preerase_gate,role=%u,iteration=%u,denied=%u\n",id,iteration,denied);
            }
        }
#endif
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
        sample_t before = {0}, after = {0};
        if (!pass && !net_snapshot(&before)) { will_wcode_close(space); return -22; }
        load_start = esp_timer_get_time();
#endif
#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
        unsigned mix_ordinal=2*iteration+(((iteration&1u)!=0)==candidate ? 0u : 1u)+1u;
        if (!pass) {
            atomic_store(&mixed_loader_active,true);
            atomic_store(&mixed_requested,mix_ordinal);
        }
#endif
        will_status_t rc = will_wcode_acquire_page_async(space, WILL_CODE_BASE,
            pass ? NULL : pull, rt, batch, !pass && pipeline ? &bench_async : NULL);
        int64_t ready = esp_timer_get_time();
#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
        if (!pass) atomic_store(&mixed_loader_active,false);
#endif
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
        if (!pass && !net_snapshot(&after)) { will_wcode_close(space); return -23; }
#endif
        if (rc != WILL_OK) {
            printf("perf,acquire_error,%d,pulls=%u\n", rc, pulls);
            return -12;
        }
        if (fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) return -13;
        will_code_stats_t s = will_wcode_stats(space);
        printf("perf,code,%s,open_us=%lld,load_us=%lld,bytes=%llu,downloads=%llu,flash_hits=%llu,recovered=%llu,writes=%llu,erases=%llu\n",
               pass ? "reopen" : "cold", (long long)(opened-t), (long long)(ready-load_start),
               (unsigned long long)s.bytes, (unsigned long long)s.downloads,
               (unsigned long long)s.flash_hits, (unsigned long long)s.recovered,
               (unsigned long long)s.writes, (unsigned long long)s.erases);
        if (!pass) {
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
            printf("will_perf_v1,loader_window,role=%u,iteration=%u,owner_calls=%llu,owner_gap_lifetime_ms=%llu,commit_us=%llu,"
                   "queue_peak_lifetime_p0=%u,queue_max_lifetime_p0_ms=%llu,poisoned_pages=%u,pressure_reasons=%u,internal_at_end=%u,largest_internal_end=%u\n",
                   id,iteration,(unsigned long long)(after.extended.owner.calls-before.extended.owner.calls),
                   (unsigned long long)after.extended.owner.max_gap_ms,
                   (unsigned long long)(after.extended.base.commit_us-before.extended.base.commit_us),
                   (unsigned)after.extended.net.queue_peak[0],(unsigned long long)after.extended.net.queue_max_wait_ms[0],
                   (unsigned)after.extended.base.poisoned_pages,(unsigned)after.pressure.reasons,(unsigned)after.pressure.internal_free,(unsigned)after.pressure.largest_internal);
#endif
#ifdef CONFIG_WILL_TEST_WCODE_IO_AB
            io_stats(candidate ? "candidate" : "baseline", iteration, options.write_quantum,
                     options.bounce_bytes, &s, ready-load_start, prepare_us);
#endif
            printf("perf,code_stages,pull=%llu,erase=%llu,write=%llu,verify=%llu,commit=%llu,map=%llu\n",
                (unsigned long long)s.pull_us, (unsigned long long)s.erase_us, (unsigned long long)s.write_us,
                (unsigned long long)s.verify_us, (unsigned long long)s.commit_us, (unsigned long long)s.map_us);
            printf("perf,radio,pulls=%u,us=%lld,batch=%u\n", pulls, (long long)radio_us, batch);
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
            printf("perf,pipeline,wait_us=%llu,window_us=%llu,pages=%llu,fallbacks=%llu,radio_wait_us=%lld,setup_us=%lld,internal=%u,psram=%u,largest_internal=%u,loader_stack=%u\n",
                (unsigned long long)s.pull_wait_us, (unsigned long long)s.pipeline_window_us,
                (unsigned long long)s.pipeline_pages, (unsigned long long)s.pipeline_fallbacks,
                (long long)radio_wait_us, (long long)(load_start-opened),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)uxTaskGetStackHighWaterMark(NULL));
            printf("perf,code_net,tx=%llu,rx=%llu,retries=%llu,fragment_retries=%llu,fast_retries=%llu,busy=%llu,rx_dropped=%llu,mac_failed=%llu,q0=%llu,q1=%llu,q2=%llu\n",
                (unsigned long long)(after.extended.net.tx_frames-before.extended.net.tx_frames),
                (unsigned long long)(after.extended.net.rx_frames-before.extended.net.rx_frames),
                (unsigned long long)(after.extended.net.retries-before.extended.net.retries),
                (unsigned long long)(after.extended.net.fragment_retries-before.extended.net.fragment_retries),
                (unsigned long long)(after.extended.net.fast_retries-before.extended.net.fast_retries),
                (unsigned long long)(after.extended.net.busy_windows-before.extended.net.busy_windows),
                (unsigned long long)(after.extended.net.rx_dropped-before.extended.net.rx_dropped),
                (unsigned long long)(after.extended.net.mac_failed-before.extended.net.mac_failed),
                (unsigned long long)(after.extended.net.queue_wait_ms[0]-before.extended.net.queue_wait_ms[0]),
                (unsigned long long)(after.extended.net.queue_wait_ms[1]-before.extended.net.queue_wait_ms[1]),
                (unsigned long long)(after.extended.net.queue_wait_ms[2]-before.extended.net.queue_wait_ms[2]));
            if (pipeline && s.pipeline_pages != 1 && s.pipeline_fallbacks != 1) return -24;
            if (!pipeline && (s.pipeline_pages || s.pipeline_fallbacks)) return -25;
#endif
            if (pulls != (WILL_CODE_SIZE + batch - 1) / batch || s.downloads != 1 || s.bytes != WILL_CODE_SIZE) return -14;
        } else {
            if (s.recovered != 1 || s.flash_hits != 1 || s.downloads || s.writes) return -15;
            unsigned sum = 0;
            t = esp_timer_get_time();
            for (unsigned i = 0; i < 1000; ++i) {
                if (will_wcode_acquire_page(space, WILL_CODE_BASE, NULL, NULL, 4096)) return -16;
                sum += fn(i);
                if (will_wcode_release_page(space, WILL_CODE_BASE)) return -17;
            }
            int64_t elapsed = esp_timer_get_time() - t;
            s = will_wcode_stats(space);
            if (sum != 500500 || s.mapping_hits != 1000) return -18;
            printf("perf,hot,calls=1000,us=%lld,hits=1000\n", (long long)elapsed);
        }
        if (will_wcode_close(space)) return -19;
#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
        if (!pass) {
            int64_t deadline=esp_timer_get_time()+10000000;
            while (atomic_load(&mixed_completed)<mix_ordinal &&
                   !atomic_load(&mixed_error) && esp_timer_get_time()<deadline)
                vTaskDelay(pdMS_TO_TICKS(10));
            if (atomic_load(&mixed_completed)<mix_ordinal || atomic_load(&mixed_error)) return -29;
        }
#endif
    }
    return 1;
}

static int code_bench(void) {
#ifdef CONFIG_WILL_TEST_WCODE_IO_AB
    for (unsigned i=0; i<CONFIG_WILL_TEST_WCODE_AB_PAIRS; ++i) {
        for (unsigned j=0; j<2; ++j) {
            int rc = code_bench_once(i, true, ((i+j)&1u) != 0);
            if (rc != 1) return rc;
        }
    }
#else
    for (unsigned i = 0; i < 5; ++i) {
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
        /* Reverse pair ordering on alternating rounds to avoid deterministic
         * cache/erase warmup bias. Each cold test invalidates the index. */
        for (unsigned j = 0; j < 2; ++j) {
            int rc = code_bench_once(i, ((i+j)&1u) != 0, false);
            if (rc != 1) return rc;
        }
#else
        int rc = code_bench_once(i, false, false);
        if (rc != 1) return rc;
#endif
    }
#endif
    return 1;
}

static void loader(void *arg) {
    (void)arg;
    int result = code_bench();
    atomic_store(&loaded, result);
    vTaskDelete(NULL);
}

static bool check(unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (buf[i] != (uint8_t)(i * 31 + 17)) return false;
    return true;
}

#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
static void mixed_report(const char *event, unsigned ordinal, will_status_t status) {
    will_wcp_stats_t stats;
    will_wcp_stats(will_runtime_transport(rt),&stats);
    printf("will_perf_v1,mixed,role=%u,ordinal=%u,op=%s,status=%u,overlap=%u,us=%lld,tx=%llu,rx=%llu,retries=%llu,mac_failed=%llu,q0=%llu\n",
           id,ordinal,event,(unsigned)status,(unsigned)mixed_overlap,
           (long long)(esp_timer_get_time()-mixed_sent),
           (unsigned long long)(stats.tx_frames-mixed_stats.tx_frames),
           (unsigned long long)(stats.rx_frames-mixed_stats.rx_frames),
           (unsigned long long)(stats.retries-mixed_stats.retries),
           (unsigned long long)(stats.mac_failed-mixed_stats.mac_failed),
           (unsigned long long)(stats.queue_wait_ms[0]-mixed_stats.queue_wait_ms[0]));
}
static void mixed_fetch_done(will_status_t status,void *ctx) {
    (void)ctx;
    mixed_pending=false;
    if (!status && !check(4)) status=WILL_ERR_INVALID;
    mixed_report("fetch",mixed_phase,status);
    if (status) atomic_store(&mixed_error,-31);
    else mixed_stage=2;
}
static void mixed_move_done(will_status_t status,will_page_id_t page,void *ctx) {
    (void)ctx;
    mixed_pending=false;
    if (!status && (page!=PAGE || will_mem_read(will_runtime_memory(rt),ref,0,buf,SIZE) || !check(SIZE)))
        status=WILL_ERR_INVALID;
    mixed_report(id==1?"acquire":"return",id==1?mixed_phase:mixed_provider+1,status);
    if (status) atomic_store(&mixed_error,-32);
    else if (id==1) mixed_stage=3;
    else ++mixed_provider;
}
static bool mixed_tick(will_wdsm_memory_t *m,will_wcp_t *net,const will_page_entry_t *e) {
    if (atomic_load(&mixed_error)) { finish(atomic_load(&mixed_error)); return true; }
    if (mixed_pending) return true;
    if (id==1) {
        unsigned req=atomic_load(&mixed_requested);
        if (!req || req==atomic_load(&mixed_completed)) return false;
        if (req!=mixed_phase) { mixed_phase=req; mixed_stage=1; }
        if (mixed_stage==3 && e->state==WILL_PAGE_OWNED && e->owner==2) {
            atomic_store(&mixed_completed,req); mixed_stage=0; return false;
        }
        if ((mixed_stage!=1 && mixed_stage!=2) || e->state!=WILL_PAGE_OWNED || e->owner!=2)
            return true;
    } else if (e->state!=WILL_PAGE_OWNED || e->owner!=1) return false;
    mixed_pending=true;
    mixed_overlap=id==1 && atomic_load(&mixed_loader_active);
    mixed_sent=esp_timer_get_time();
    will_wcp_stats(net,&mixed_stats);
    memset(buf,0,id==1 && mixed_stage==1?4:SIZE);
    will_status_t rc=(id==1 && mixed_stage==1)?will_mem_fetch(m,ref,0,buf,4,5000,mixed_fetch_done,NULL):
        will_mem_acquire(m,ref,5000,mixed_move_done,NULL);
    if (rc != WILL_OK) {
        mixed_pending=false;
        if (rc!=WILL_ERR_BUSY) { mixed_report("submit",id==1?mixed_phase:mixed_provider+1,rc); finish(rc); }
    }
    return true;
}
#endif

static void alloc_done(will_status_t status, will_page_id_t page, void *ctx) {
    (void)ctx;
    pending = false;
    if (status || page != PAGE + allocated_count) { finish(-1); return; }
    if (++allocated_count != 1) return;
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    for (unsigned i = 0; i < SIZE; ++i) buf[i] = (uint8_t)(i * 31 + 17);
    int64_t t = esp_timer_get_time();
    for (unsigned i = 0; i < 32; ++i)
        if (will_mem_write(m, ref, 0, buf, SIZE)) { finish(-2); return; }
    int64_t mid = esp_timer_get_time();
    for (unsigned i = 0; i < 32; ++i)
        if (will_mem_read(m, ref, 0, buf, SIZE)) { finish(-3); return; }
    int64_t end = esp_timer_get_time();
    if (!check(SIZE)) { finish(-4); return; }
    printf("perf,local,n=32,size=4096,write_us=%lld,read_us=%lld\n",
           (long long)(mid-t), (long long)(end-mid));
}

static void fetch_done(will_status_t status, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    unsigned n = fetches < rounds ? 4 : SIZE;
    pending = false;
    if (status || !check(n)) { finish(-5); return; }
    printf("perf,fetch,%u,%lld\n", n, (long long)us);
    ++fetches;
}

static void moved(will_status_t status, will_page_id_t page, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    pending = false;
    if (status) { finish(status); return; }
    if (page == FLAG && id == 1 && atomic_load(&loaded) == 1) { finish(0); return; }
    if (page != PAGE || will_mem_read(will_runtime_memory(rt), ref, 0, buf, SIZE) ||
        !check(SIZE)) { finish(-6); return; }
    will_wcp_stats_t current;
    will_wcp_stats(will_runtime_transport(rt), &current);
    if (records < 100) timings[records++] = us;
    printf("perf,move,%u,%lld,retries=%llu,fast=%llu,q0=%llu,q1=%llu,q2=%llu,mac_ok=%llu,mac_fail=%llu,fragment_retries=%llu,busy_windows=%llu\n", id, (long long)us,
           (unsigned long long)(current.retries-txn.retries), (unsigned long long)(current.fast_retries-txn.fast_retries),
           (unsigned long long)(current.queue_wait_ms[0]-txn.queue_wait_ms[0]), (unsigned long long)(current.queue_wait_ms[1]-txn.queue_wait_ms[1]), (unsigned long long)(current.queue_wait_ms[2]-txn.queue_wait_ms[2]),
           (unsigned long long)(current.mac_ok-txn.mac_ok), (unsigned long long)(current.mac_failed-txn.mac_failed),
           (unsigned long long)(current.fragment_retries-txn.fragment_retries), (unsigned long long)(current.busy_windows-txn.busy_windows));
    ++moves;
}

static void tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)ctx;
    will_runtime_update(rt, now);
    trace_collect();
    if (finished) return;
    if (!start) { start = now; will_wcp_stats(net, &baseline); }
    if (now - start > 600000) { finish(-7); return; }
    if (will_runtime_state(rt) != WILL_RUNTIME_ACTIVE) {
        if (now - last_diag >= 5000) {
            will_wcp_node_status_t peer = {0};
            will_wcp_stats_t stats;
            will_wcp_node_status(net, 3-id, &peer);
            will_wcp_stats(net, &stats);
            printf("perf,join,%u,state=%u,online=%u,clock=%u,rx=%llu,tx=%llu,invalid=%llu,auth=%llu,mac_failed=%llu\n",
                id, (unsigned)will_runtime_state(rt), (unsigned)peer.online, (unsigned)peer.clock_valid,
                (unsigned long long)stats.rx_frames, (unsigned long long)stats.tx_frames,
                (unsigned long long)stats.invalid, (unsigned long long)stats.auth_failed,
                (unsigned long long)stats.mac_failed);
            last_diag = now;
        }
        if (now - start > 60000) finish(-21);
        return;
    }
    if (pending) return;
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    will_page_entry_t e, flag;
    will_gaddr_space_t *dir = will_runtime_addresses(rt);
    if (will_gaddr_query(dir, PAGE, &e) || will_gaddr_query(dir, FLAG, &flag)) return;
#ifdef CONFIG_WILL_TEST_WCODE_MIXED_AB
    if (flag.owner==2 && ((id==1 && launched) || (id==2 && allocated_count>=2)) &&
        mixed_tick(m,net,&e)) return;
#endif
    pending = true;
    sent = esp_timer_get_time();
    will_wcp_stats(net, &txn);
    will_status_t rc;
    if (id == 2 && allocated_count < 2) {
        rc = will_mem_alloc(m, allocated_count ? 1 : SIZE, &allocated, 5000, alloc_done, NULL);
    } else if (id == 1 && flag.owner == 2 && fetches < 2*rounds) {
        unsigned n = fetches < rounds ? 4 : SIZE;
        memset(buf, 0, n);
        rc = will_mem_fetch(m, ref, 0, buf, n, 5000, fetch_done, NULL);
    } else if (moves < rounds/2 && (id == 2 || fetches == 2*rounds) &&
               e.state == WILL_PAGE_OWNED && e.owner == 3-id &&
               e.ownership == 2*moves + id) {
        memset(buf, 0, SIZE);
        rc = will_mem_acquire(m, ref, 5000, moved, NULL);
    } else if (id == 1 && e.owner == 2 && moves == rounds/2 &&
               (e.ownership == rounds+1 || launched)) {
        if (!launched) {
            launched = true;
            if (xTaskCreate(loader, "perf_code", 12288, NULL, 3, NULL) != pdPASS)
                finish(-8);
        }
        int result = atomic_load(&loaded);
        if (result <= 0) {
            if (result < 0) finish(result);
            pending = false;
            return;
        }
        will_mem_ref_t marker = {BASE + FLAG * SIZE, 1};
        rc = will_mem_acquire(m, marker, 5000, moved, NULL);
    } else {
        pending = false;
        if (id == 2 && moves == rounds/2 && flag.owner == 1) finish(0);
        return;
    }
    if (rc != WILL_OK) {
        pending = false;
        if (rc != WILL_ERR_BUSY) finish(rc);
    }
}

void bench_runtime(const bench_profile_t *profile) {
    id = profile->wcp.local_id;
#ifdef CONFIG_WILL_TEST_FLASH_AB
    printf("perf,start,%u\n", id);
    /* Same stack budget as the real WCODE loader, before any radio owner. */
    if (id==2) {
        int reason=flash_ab();
        printf("perf,result,%u,%s,reason=%d\n",id,reason?"FAIL":"PASS",reason);
    } else if (xTaskCreate(flash_ab_task,"perf_flash",12288,NULL,3,NULL)!=pdPASS) {
        printf("perf,result,%u,FAIL,reason=-8\n",id);
    }
    return;
#endif
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
    rounds = 0;
#endif
    will_runtime_code_t blob = {.id = 7, .size = WILL_CODE_SIZE};
    if (id == 2) {
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
        provider_rows=heap_caps_calloc(PROVIDER_ROUNDS,sizeof(*provider_rows),MALLOC_CAP_SPIRAM);
        provider_base=heap_caps_calloc(1,sizeof(*provider_base),MALLOC_CAP_SPIRAM);
        if (!provider_rows || !provider_base) { puts("perf,FAIL,provider_trace"); return; }
#endif
        // RV32 addi a0,a0,1; ret. The remaining bytes exercise the entire negotiated page transfer.
        uint32_t *words = heap_caps_malloc(WILL_CODE_SIZE, MALLOC_CAP_SPIRAM);
        if (!words) { puts("perf,FAIL,image"); return; }
        for (unsigned i = 0; i < WILL_CODE_SIZE / 4; ++i) words[i] = 0x00000013;
        words[0] = 0x00150513;
        words[1] = 0x00008067;
        blob.bytes = (void *)words;
    }
    const will_runtime_config_t config = {
        .network = profile->wcp, .master = profile->master, .roster = profile->roster,
        .base = BASE, .page_size = SIZE, .job_priority = 3, .pages = &manifest,
        .images = id == 2 ? &blob : NULL, .image_count = id == 2,
#ifdef CONFIG_WILL_TEST_WCODE_PIPELINE
        .code_observed = provider_seen,
#endif
    };
    if (profile->master != 1 || profile->roster != 3 || !profile->wcp.secure ||
        !(rt = will_runtime_open(&config))) { puts("perf,FAIL,open"); return; }
    if (rounds) {
        traces = heap_caps_calloc(TRACE_SLOTS, sizeof(*traces), MALLOC_CAP_SPIRAM);
        if (!traces) { puts("perf,FAIL,traces"); return; }
        will_wdsm_trace_enable(will_runtime_memory(rt), true);
    }
    printf("perf,start,%u\n", id);
    while (will_wcp_espnow_step(will_runtime_transport(rt), tick, NULL)) {}
    finish(-9);
    // Keep runtime and its borrowed config alive if a loader is still blocked.
    for (;;) vTaskDelay(portMAX_DELAY);
}
