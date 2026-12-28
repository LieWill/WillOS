#include "runtime_probe.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/mapping.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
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
static unsigned id, fetches, moves;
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

static void finish(int reason) {
    if (finished) return;
    finished = true;
    trace_collect();
    for (unsigned i=0; i<TRACE_SLOTS; ++i) {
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
static int64_t radio_us;
static will_status_t pull(void *ctx, const will_code_page_t *page, unsigned off,
                          void *out, unsigned n) {
    int64_t t = esp_timer_get_time();
    will_status_t rc = will_runtime_page_pull(ctx, page, off, out, n);
    radio_us += esp_timer_get_time() - t;
    ++pulls;
    return rc;
}

static int code_bench_once(unsigned iteration) {
    (void)iteration;
    pulls = 0; radio_us = 0;
    will_port_store_t store;
    will_code_backend_t io;
    if (!will_wcode_flash_backend(&store, &io) ||
        store.partition->address != 0x700000 || store.partition->size != 0x100000 ||
        !io.erase(io.ctx, 0, WILL_CODE_SIZE)) return -10;
    io.map_rx = map_rx;
    io.unmap = unmap;
    io.mappings = 1;
    unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
    for (unsigned pass = 0; pass < 2; ++pass) {
        int64_t t = esp_timer_get_time();
        will_code_space_t *space = will_wcode_open(&manifest, io);
        if (!space) return -11;
        int64_t opened = esp_timer_get_time();
        unsigned batch = pass ? 4096 : will_runtime_page_pull_batch(rt, &image);
        if (!batch) { will_wcode_close(space); return -20; }
        will_status_t rc = will_wcode_acquire_page(space, WILL_CODE_BASE,
                                                  pass ? NULL : pull, rt, batch);
        int64_t ready = esp_timer_get_time();
        if (rc != WILL_OK) {
            printf("perf,acquire_error,%d,pulls=%u\n", rc, pulls);
            return -12;
        }
        if (fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) return -13;
        will_code_stats_t s = will_wcode_stats(space);
        printf("perf,code,%s,open_us=%lld,load_us=%lld,bytes=%llu,downloads=%llu,flash_hits=%llu,recovered=%llu,writes=%llu,erases=%llu\n",
               pass ? "reopen" : "cold", (long long)(opened-t), (long long)(ready-opened),
               (unsigned long long)s.bytes, (unsigned long long)s.downloads,
               (unsigned long long)s.flash_hits, (unsigned long long)s.recovered,
               (unsigned long long)s.writes, (unsigned long long)s.erases);
        if (!pass) {
            printf("perf,code_stages,pull=%llu,erase=%llu,write=%llu,verify=%llu,commit=%llu,map=%llu\n",
                (unsigned long long)s.pull_us, (unsigned long long)s.erase_us, (unsigned long long)s.write_us,
                (unsigned long long)s.verify_us, (unsigned long long)s.commit_us, (unsigned long long)s.map_us);
            printf("perf,radio,pulls=%u,us=%lld,batch=%u\n", pulls, (long long)radio_us, batch);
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
    }
    return 1;
}

static int code_bench(void) {
    for (unsigned i = 0; i < 5; ++i) {
        int rc = code_bench_once(i);
        if (rc != 1) return rc;
    }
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
    unsigned n = fetches < N ? 4 : SIZE;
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
    pending = true;
    sent = esp_timer_get_time();
    will_wcp_stats(net, &txn);
    will_status_t rc;
    if (id == 2 && allocated_count < 2) {
        rc = will_mem_alloc(m, allocated_count ? 1 : SIZE, &allocated, 5000, alloc_done, NULL);
    } else if (id == 1 && flag.owner == 2 && fetches < 2*N) {
        unsigned n = fetches < N ? 4 : SIZE;
        memset(buf, 0, n);
        rc = will_mem_fetch(m, ref, 0, buf, n, 5000, fetch_done, NULL);
    } else if (moves < N/2 && (id == 2 || fetches == 2*N) &&
               e.state == WILL_PAGE_OWNED && e.owner == 3-id &&
               e.ownership == 2*moves + id) {
        memset(buf, 0, SIZE);
        rc = will_mem_acquire(m, ref, 5000, moved, NULL);
    } else if (id == 1 && e.ownership == N+1 && e.owner == 2 && moves == N/2) {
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
        if (id == 2 && moves == N/2 && flag.owner == 1) finish(0);
        return;
    }
    if (rc != WILL_OK) {
        pending = false;
        if (rc != WILL_ERR_BUSY) finish(rc);
    }
}

void bench_runtime(const bench_profile_t *profile) {
    id = profile->wcp.local_id;
    will_runtime_code_t blob = {.id = 7, .size = WILL_CODE_SIZE};
    if (id == 2) {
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
    };
    if (profile->master != 1 || profile->roster != 3 || !profile->wcp.secure ||
        !(rt = will_runtime_open(&config))) { puts("perf,FAIL,open"); return; }
    traces = heap_caps_calloc(TRACE_SLOTS, sizeof(*traces), MALLOC_CAP_SPIRAM);
    if (!traces) { puts("perf,FAIL,traces"); return; }
    will_wdsm_trace_enable(will_runtime_memory(rt), true);
    printf("perf,start,%u\n", id);
    while (will_wcp_espnow_step(will_runtime_transport(rt), tick, NULL)) {}
    finish(-9);
    // Keep runtime and its borrowed config alive if a loader is still blocked.
    for (;;) vTaskDelay(portMAX_DELAY);
}
