// Dual-C61 benchmark v1. The owner runs the memory state machine.
// After migration, the loader owns the sample buffer until atomic handoff.
#include "pair.h"
#include "willos/net/wcp_espnow.h"
#include "esp_system.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/mapping.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>


enum { BASE = 0x10000000, SIZE = 4096, PAGE = 32, FLAG = 33,
       WARM = 3, COUNT = 100, RUNS = COUNT + WARM, COLD = 5, HOT = 1000 };
static const will_mem_ref_t ref = {BASE + PAGE * SIZE, 1};
static const will_code_page_t image = {
    .unit = {.id = 7, .version = 1, .abi = 1, .provider = 2,
             .logical_address = WILL_CODE_BASE, .byte_size = WILL_CODE_SIZE,
             .sha256 = {0xbf, 0x60, 0x7c, 0x3e, 0xe0, 0x1e, 0x4b, 0x10, 0x4d, 0x3d, 0x30, 0x55, 0x25, 0x90, 0x6d, 0x80, 0x55, 0x3e, 0x69, 0x6f, 0xa6, 0xca, 0x43, 0xeb, 0xec, 0x1f, 0x2c, 0x97, 0xf2, 0x88, 0x2c, 0x80}},
};
static const will_code_manifest_t manifest = {.pages = &image, .count = 1};
static uint8_t buf[SIZE];
static will_runtime_t *rt;

static const unsigned id = BENCH_NODE;
static unsigned moves, fetches, allocated_count;
static bool finished, pending, launched;
static atomic_int loaded;
static int64_t sent;
static uint64_t start;
static will_mem_ref_t allocated;
static will_wcp_trace_t trace;
static will_wcp_stats_t txn;
static unsigned loader_stack;

typedef struct {
    const char *name;
    unsigned bytes, ops, index;
    int64_t us;
    uint64_t retry, fast, mac_fail, busy, queue;
} sample_t;
static sample_t *samples;
static unsigned used;
enum { CAPACITY = 5 * RUNS + 3 * COLD };

static void record(const char *name, unsigned bytes, unsigned ops,
                   unsigned index, int64_t us, bool owner) {
    configASSERT(used < CAPACITY);
    sample_t *row = &samples[used++];
    *row = (sample_t){.name=name, .bytes=bytes, .ops=ops, .index=index, .us=us};
    if (owner) {
        will_wcp_stats_t cur;
        will_wcp_stats(will_runtime_transport(rt), &cur);
        row->retry = cur.retries - txn.retries;
        row->fast = cur.fast_retries - txn.fast_retries;
        row->mac_fail = cur.mac_failed - txn.mac_failed;
        row->busy = cur.busy_windows - txn.busy_windows;
        for (int i = 0; i < 3; ++i)
            row->queue += cur.queue_wait_ms[i] - txn.queue_wait_ms[i];
    }
}

static void finish(int reason) {
    if (finished) return;
    finished = true;
    if (!reason) {
        will_wcp_stats_t n;
        will_wcp_stats(will_runtime_transport(rt), &n);
        printf("BENCH_TOTAL node=%u tx=%llu rx=%llu retries=%llu fast=%llu fragment=%llu "
               "mac_failed=%llu dropped=%llu auth_failed=%llu ctrl_wait_ms=%llu data_wait_ms=%llu "
               "feedback_late=%u avoided=%u min_heap=%u largest=%u min_psram=%u stack=%u loader_stack=%u\n",
               id, n.tx_frames, n.rx_frames, n.retries, n.fast_retries, n.fragment_retries,
               n.mac_failed, n.rx_dropped, n.auth_failed, trace.credit_wait_ms[0],
               trace.credit_wait_ms[1], (unsigned)trace.feedback_retry_ordered,
               (unsigned)trace.feedback_due_retry_avoided,
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
               (unsigned)uxTaskGetStackHighWaterMark(NULL), loader_stack);
        for (unsigned i = 0; i < used; ++i) {
            const sample_t *r = &samples[i];
            printf("BENCH_SAMPLE node=%u case=%s bytes=%u ops=%u i=%u us=%lld "
                   "retry=%llu fast=%llu mac_fail=%llu busy=%llu queue_ms=%llu\n",
                   id, r->name, r->bytes, r->ops, r->index, r->us,
                   r->retry, r->fast, r->mac_fail, r->busy, r->queue);
        }
    }
    printf("BENCH_END node=%u status=%s reason=%d\n", id, reason ? "FAIL" : "PASS", reason);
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

static int code_round(unsigned index) {
    will_port_store_t store;
    will_code_backend_t io;
    if (!will_wcode_flash_backend(&store, &io) ||
        store.partition->address != 0x700000 || store.partition->size != 0x100000)
        return -10;
    io.map_rx = map_rx;
    io.unmap = unmap;
    io.mappings = 1;
    const will_wcode_loader_config_t remote = {
        .pull = pull, .async_pull = bench_async, .ctx = rt,
        .planner = will_runtime_page_pull_plan, .batch = will_runtime_page_pull_batch,
        .io = {.bounce_bytes=1024, .write_quantum=1024}
    };
    const will_wcode_loader_config_t offline = {0};
    unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
    pulls = 0;
    radio_us = radio_wait_us = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        int64_t t = esp_timer_get_time();
        will_code_space_t *space = will_wcode_open(&manifest, io);
        int64_t open_us = esp_timer_get_time() - t;
        if (!space) return -11;
        if (!pass) {
            will_status_t rc = will_wcode_evict_page(space, image.unit.id);
            if (rc != WILL_OK && rc != WILL_ERR_NOT_FOUND) return -12;
            if (will_wcode_configure_io(space, &remote.io)) return -13;
        }
        will_code_stats_t before = will_wcode_stats(space);
        t = esp_timer_get_time();
        int rc = will_wcode_acquire_lazy(space, WILL_CODE_BASE, pass ? &offline : &remote);
        int64_t elapsed = esp_timer_get_time() - t;
        if (rc || fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) return -14;
        will_code_stats_t a = will_wcode_stats(space);
        record(pass ? "reopen" : "cold", WILL_CODE_SIZE, 1, index, elapsed, false);
        if (!pass) {
            if (!pulls || a.downloads != 1 || a.bytes != WILL_CODE_SIZE) return -15;
        } else if (a.recovered != 1 || a.flash_hits != 1 || a.downloads || a.writes) {
            return -16;
        }
        printf("BENCH_STAGE node=1 case=%s i=%u open_us=%lld plan_us=%llu lookup_us=%llu "
               "pulls=%u radio_us=%lld wait_us=%lld erase_us=%llu write_us=%llu verify_us=%llu "
               "commit_us=%llu map_us=%llu pipeline=%llu fallback=%llu bounce=%llu bounce_fallback=%llu "
               "sectors=%llu internal=%llu external=%llu\n",
               pass ? "reopen" : "cold", index, open_us, a.plan_wait_us, a.lookup_us,
               pass ? 0 : pulls, pass ? 0LL : radio_us, pass ? 0LL : radio_wait_us,
               a.erase_us - before.erase_us, a.write_us - before.write_us, a.verify_us,
               a.commit_us - before.commit_us, a.map_us, a.pipeline_pages, a.pipeline_fallbacks,
               a.bounce_bytes, a.bounce_fallbacks, a.erase_sector_count - before.erase_sector_count,
               a.program_internal_bytes, a.program_external_bytes);
        if (pass) {
            unsigned sum = 0;
            t = esp_timer_get_time();
            for (unsigned i = 0; i < HOT; ++i) {
                if (will_wcode_acquire_lazy(space, WILL_CODE_BASE, &offline)) return -17;
                sum += fn(i);
                if (will_wcode_release_page(space, WILL_CODE_BASE)) return -18;
            }
            elapsed = esp_timer_get_time() - t;
            if (sum != HOT * (HOT + 1) / 2 || will_wcode_stats(space).mapping_hits != HOT)
                return -19;
            record("hot", 0, HOT, index, elapsed, false);
        }
        if (will_wcode_close(space)) return -20;
    }
    return 0;
}

static void loader(void *arg) {
    (void)arg;
    int rc = 0;
    for (unsigned n = 4; n <= SIZE && !rc; n *= 1024) {
        for (unsigned i = 0; i < RUNS; ++i) {
            memset(buf, 0, n);
            int64_t t = esp_timer_get_time();
            rc = will_runtime_page_pull(rt, &image, 0, buf, n);
            int64_t us = esp_timer_get_time() - t;
            if (rc) break;
            for (unsigned k = 0; k < n / 4; ++k) {
                uint32_t word;
                memcpy(&word, buf + 4*k, 4);
                if (word != (k == 0 ? 0x00150513 : k == 1 ? 0x00008067 : 0x13))
                    rc = -22;
            }
            if (rc) break;
            if (i >= WARM) record("rpc", n, 1, i-WARM, us, false);
        }
    }
    for (unsigned i = 0; i < COLD && !rc; ++i) rc = code_round(i);
    loader_stack = uxTaskGetStackHighWaterMark(NULL);
    atomic_store(&loaded, rc ? -abs(rc) : 1);
    vTaskDelete(NULL);
}

static bool check(unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (buf[i] != (uint8_t)(i * 31 + 17)) return false;
    return true;
}

static void alloc_done(will_status_t status, will_page_id_t page, void *ctx) {
    (void)ctx;
    pending = false;
    if (status || page != PAGE + allocated_count) { finish(-1); return; }
    if (++allocated_count != 1) return;
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    for (unsigned i = 0; i < SIZE; ++i) buf[i] = (uint8_t)(i * 31 + 17);

    for (unsigned i = 0; i < RUNS; ++i) {
        int64_t t = esp_timer_get_time();
        for (unsigned j = 0; j < 32; ++j)
            if (will_mem_write(m, ref, 0, buf, SIZE)) { finish(-2); return; }
        int64_t mid = esp_timer_get_time();
        memset(buf, 0, SIZE);
        int64_t read = esp_timer_get_time();
        for (unsigned j = 0; j < 32; ++j)
            if (will_mem_read(m, ref, 0, buf, SIZE)) { finish(-3); return; }
        int64_t end = esp_timer_get_time();
        if (!check(SIZE)) { finish(-4); return; }
        if (i >= WARM) {
            record("write", SIZE, 32, i-WARM, mid-t, false);
            record("read", SIZE, 32, i-WARM, end-read, false);
        }
    }
}

static void fetch_done(will_status_t status, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    unsigned n = fetches < RUNS ? 4 : SIZE;
    pending = false;
    if (status || !check(n)) { finish(-5); return; }
    unsigned i = fetches++ % RUNS;
    if (i >= WARM) record("fetch", n, 1, i-WARM, us, true);
}

static uint64_t complete_at;
static void moved(will_status_t status, will_page_id_t page, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    pending = false;
    if (status) { finish(status); return; }
    if (page == FLAG && id == 1 && atomic_load(&loaded) == 1) { complete_at = esp_timer_get_time()/1000 + 2000; return; }
    if (page != PAGE || will_mem_read(will_runtime_memory(rt), ref, 0, buf, SIZE) ||
        !check(SIZE)) { finish(-6); return; }

    if (moves >= WARM) record("move", SIZE, 1, moves-WARM, us, true);
    ++moves;
}

static void tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)ctx;
    will_runtime_update(rt, now);
    if (finished) return;
    if (!start) start = now;
    if (complete_at) {
        if (now >= complete_at) finish(0);
        return;
    }
    if (now - start > 150000) { finish(-7); return; }
    if (will_runtime_state(rt) != WILL_RUNTIME_ACTIVE) return;
    if (pending) return;
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    will_page_entry_t e, flag;
    will_gaddr_space_t *dir = will_runtime_addresses(rt);
    if (will_gaddr_query(dir, PAGE, &e) || will_gaddr_query(dir, FLAG, &flag)) return;
    pending = true;
    will_wcp_stats(net, &txn);
    will_status_t rc;
    sent = esp_timer_get_time();
    if (id == 2 && allocated_count < 2) {
        rc = will_mem_alloc(m, allocated_count ? 1 : SIZE, &allocated, 5000, alloc_done, NULL);
    } else if (id == 1 && flag.owner == 2 && fetches < 2*RUNS) {
        unsigned n = fetches < RUNS ? 4 : SIZE;
        memset(buf, 0, n);
        sent = esp_timer_get_time();
        rc = will_mem_fetch(m, ref, 0, buf, n, 5000, fetch_done, NULL);
    } else if (moves < RUNS && (id == 2 || fetches == 2*RUNS) &&
               e.state == WILL_PAGE_OWNED && e.owner == 3-id &&
               e.ownership == 2*moves + id) {
        memset(buf, 0, SIZE);
        sent = esp_timer_get_time();
        rc = will_mem_acquire(m, ref, 5000, moved, NULL);
    } else if (id == 1 && e.owner == 2 && moves == RUNS &&
               (e.ownership == 2*RUNS+1 || launched)) {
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
        if (id == 2 && moves == RUNS && flag.owner == 1) complete_at = now + 2000;
        return;
    }
    if (rc != WILL_OK) {
        pending = false;
        if (rc != WILL_ERR_BUSY) finish(rc);
    }
}


void app_main(void) {
    _Static_assert(sizeof((uint8_t[])MAC_1) == 6 && sizeof((uint8_t[])MAC_2) == 6 &&
                   sizeof((uint8_t[])BENCH_PMK) == 16 && sizeof((uint8_t[])BENCH_LMK) == 16,
                   "Specify both STA MACs and keys in pair.h");
    // USB Serial/JTAG may re-enumerate on reset. Allow the host to attach
    // before the only profile record, outside every measured interval.
    vTaskDelay(pdMS_TO_TICKS(8000));
    printf("\nBENCH_BEGIN node=%u version=1 idf=%s count=%u warm=%u cold=%u channel=%u master=1 frame=1470\n",
           id, esp_get_idf_version(), COUNT, WARM, COLD, BENCH_CHANNEL);
    static will_wcp_espnow_config_t radio = {
        .channel = BENCH_CHANNEL, .pmk = BENCH_PMK, .secure = true, .peer_count = 1
    };
    will_wcp_config_t net = {
        .local_id = BENCH_NODE, .secure = true, .credit_wait = true, .frame_limit = 1470,
        .peer_count = 1,
        .peers = {{.id = 3-BENCH_NODE, .encrypted = true, .lmk = BENCH_LMK,
#if BENCH_NODE == 1
                   .mac = MAC_2
#else
                   .mac = MAC_1
#endif
        }}
    };
    radio.peers[0] = net.peers[0];
    net.transport = will_wcp_espnow_transport(&radio);
    if (will_wcp_espnow_next_epoch(id, &net.epoch) != ESP_OK) { finish(-23); return; }
    samples = heap_caps_calloc(CAPACITY, sizeof(*samples), MALLOC_CAP_SPIRAM);
    if (!samples) { finish(-24); return; }
    will_runtime_code_t blob = {.id = 7, .size = WILL_CODE_SIZE};
    if (id == 2) {
        // RV32 addi a0,a0,1; ret. The remaining bytes exercise the entire negotiated page transfer.
        uint32_t *words = heap_caps_malloc(WILL_CODE_SIZE, MALLOC_CAP_SPIRAM);
        if (!words) { finish(-25); return; }
        for (unsigned i = 0; i < WILL_CODE_SIZE / 4; ++i) words[i] = 0x00000013;
        words[0] = 0x00150513;
        words[1] = 0x00008067;
        blob.bytes = (void *)words;
    }
    const will_runtime_config_t config = {
        .network = net, .master = 1, .roster = 3,
        .base = BASE, .page_size = SIZE, .job_priority = 3, .pages = &manifest,
        .images = id == 2 ? &blob : NULL, .image_count = id == 2,

    };
    rt = will_runtime_open(&config);
    if (!rt || !will_wcp_trace_attach(will_runtime_transport(rt), &trace)) {
        finish(-26);
        return;
    }
    while (will_wcp_espnow_step(will_runtime_transport(rt), tick, NULL)) {}
    finish(-9);
    // Keep runtime and its borrowed config alive if a loader is still blocked.
    for (;;) vTaskDelay(portMAX_DELAY);
}
