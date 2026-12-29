// Dual-C61 benchmark v2. The owner runs the memory state machine.
// After migration, the loader owns the sample buffer until atomic handoff.
#include "pair.h"
#include "bench_identity.h"
#include "run_command.h"
#include "esp_app_desc.h"
#include "sdkconfig.h"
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
       WARM = 3, COUNT = 200, FETCH_RUNS = COUNT + WARM,
       MOVES = 100,
#ifdef BENCH_MIGRATION
       MOVE_RUNS = MOVES + 4,
#else
       MOVE_RUNS = MOVES + WARM,
#endif
       LOCAL = 100, LOCAL_RUNS = LOCAL + WARM,
       COLD = BENCH_FULL ? 5 : 0, HOT = 1000, OWNER_PRIORITY = 5,
       EXPECT_FRAME = 1470, EXPECT_STRIDE = 1438, EXPECT_SINGLE = 1442,
       EXPECT_MESSAGE = 8192 };
static char nonce[33], app_hash[65];
static will_net_profile_t profile;
static bool credit_enabled, link_recorded;
static unsigned local_batches;
static const char *const mode = BENCH_FULL ? "full" : "network";
static const will_mem_ref_t ref = {BASE + PAGE * SIZE, 1};
static const will_mem_ref_t marker = {BASE + FLAG * SIZE, 1};
static uint8_t peer_nonce[32];
static uint64_t nonce_wait_start;
static bool nonce_verified;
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
static atomic_bool aborted;
static int64_t sent;
static uint64_t start;
static will_mem_ref_t allocated;
static will_wcp_trace_t trace;
static will_wcp_stats_t txn;
static unsigned loader_stack;

typedef struct {
    const char *name;
    unsigned bytes, ops, index;
#ifdef BENCH_SNAPSHOT
    unsigned tx, rx;
#endif
    int64_t us;
    uint64_t retry, fast, mac_fail, busy, queue;
} sample_t;
static sample_t *samples;
static unsigned used;
enum { CAPACITY = 4 * COUNT + MOVES + 3 * COLD };
typedef struct {
    unsigned index, pulls;
    bool reopen;
    int64_t open_us, radio_us, wait_us;
    uint64_t plan_us, lookup_us, erase_us, write_us, verify_us, commit_us, map_us;
    uint64_t pipeline, fallback, bounce, bounce_fallback, sectors, internal, external;
#if defined(WILL_WCODE_DMA_STATS_VERSION) && WILL_WCODE_DMA_ENABLED
    uint64_t dma_eligible, dma_submitted, dma_completed, dma_bytes, dma_fallback_bytes;
    uint64_t dma_timeouts, dma_setup_failures, dma_submit_failures, dma_wait_us;
#endif
} stage_t;
/* Fixed small array, used only by the loader, published before loaded=1.
 * Do not print during any measured workload or between code rounds. */
static stage_t stages[10];
static unsigned stage_count;

static void print_stages(void) {
    for (unsigned i = 0; i < stage_count; ++i) {
        const stage_t *r = &stages[i];
        printf("BENCH_STAGE node=1 case=%s i=%u open_us=%lld plan_us=%llu lookup_us=%llu "
               "pulls=%u radio_us=%lld wait_us=%lld erase_us=%llu write_us=%llu verify_us=%llu "
               "commit_us=%llu map_us=%llu pipeline=%llu fallback=%llu bounce=%llu bounce_fallback=%llu "
               "sectors=%llu internal=%llu external=%llu\n",
               r->reopen ? "reopen" : "cold", r->index, r->open_us,
               r->plan_us, r->lookup_us, r->pulls, r->radio_us, r->wait_us,
               r->erase_us, r->write_us, r->verify_us, r->commit_us, r->map_us,
               r->pipeline, r->fallback, r->bounce, r->bounce_fallback,
               r->sectors, r->internal, r->external);
#ifdef WILL_WCODE_DMA_STATS_VERSION
        if (!r->reopen) {
#if WILL_WCODE_DMA_ENABLED
            printf("BENCH_DMA node=1 i=%u configured=1 eligible=%llu submitted=%llu completed=%llu "
                   "bytes=%llu fallback_bytes=%llu timeouts=%llu setup_failures=%llu "
                   "submit_failures=%llu wait_us=%llu\n", r->index, r->dma_eligible,
                   r->dma_submitted, r->dma_completed, r->dma_bytes, r->dma_fallback_bytes,
                   r->dma_timeouts, r->dma_setup_failures, r->dma_submit_failures, r->dma_wait_us);
#else
            /* No DMA code/counters are allocated in the disabled build. */
            printf("BENCH_DMA node=1 i=%u configured=0 eligible=0 submitted=0 completed=0 "
                   "bytes=0 fallback_bytes=0 timeouts=0 setup_failures=0 submit_failures=0 wait_us=0\n",
                   r->index);
#endif
        }
#endif
    }
}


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
    if (reason) atomic_store(&aborted, true);
    if (!reason) {
        will_wcp_stats_t n;
        will_wcp_stats(will_runtime_transport(rt), &n);
        will_wcp_espnow_diag_t d;
        if (!will_wcp_espnow_diag_sample(&d)) {
            printf("BENCH_END node=%u nonce=%s status=FAIL reason=-31\n", id, nonce);
            return;
        }
        /* 852fe8d has the strict feedback counters but no per-group credit
         * duration or additional-RX avoidance counters. Flag missing fields. */
#ifdef BENCH_BASELINE_852
        const uint64_t control_wait = 0, data_wait = 0;
        const unsigned credit_timing = 0, avoid_tracking = 0, avoided = 0;
#else
        const uint64_t control_wait = trace.credit_wait_ms[0], data_wait = trace.credit_wait_ms[1];
        const unsigned credit_timing = 1, avoid_tracking = 1, avoided = trace.feedback_due_retry_avoided;
#endif
        const unsigned min_heap = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const unsigned largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const unsigned min_psram = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
        const unsigned stack = uxTaskGetStackHighWaterMark(NULL);
#ifdef BENCH_MIGRATION
        if (profile.control.phy == WILL_NET_HT40_150M ||
            profile.control.phy == WILL_NET_HT20_72M2) {
            bool wide = profile.control.phy == WILL_NET_HT40_150M;
            unsigned received = wide ? d.rx_ht40_sgi7 : d.rx_ht20_sgi7;
            printf("MIG_PHY mcs7_sgi=%u\n", (unsigned)d.cb_mcs7_sgi);
            printf("MIG_RX %s_sgi7=%u\n", wide ? "ht40" : "ht20", received);
            if (!received || !d.cb_mcs7_sgi || d.cb_mcs7_sgi != n.tx_frames) {
                printf("BENCH_END node=%u nonce=%s status=FAIL reason=-55\n", id, nonce);
                return;
            }
        }
        will_wdsm_stats_t ms;
        will_wdsm_stats(will_runtime_memory(rt), &ms);
        printf("MIG_TOTAL sparse=%llu saved=%llu received=%llu\n",
               ms.sparse_sent, ms.sparse_saved, ms.sparse_received);
#ifdef BENCH_PEER
        will_wdsm_peer_stats_t ps;
        if (!will_wdsm_peer_stats(will_runtime_memory(rt), &ps)) {
            printf("BENCH_END node=%u nonce=%s status=FAIL reason=-56\n", id, nonce);
            return;
        }
        printf("PEER_TOTAL acquired=%llu data_tx=%llu published=%llu taken=%llu redirects=%llu "
               "frozen_retries=%llu waiting=%u frozen=%u quarantined=%u online=%u "
               "beacons=%u keepalives=%u probes=%u queries=%u announcements=%u offline_events=%u alive=%u\n",
               ps.acquired, ps.data_tx, ps.published, ps.taken, ps.redirects, ps.frozen_retries,
               ps.waiting, ps.frozen, ps.quarantined, ps.online, (unsigned)ps.beacons, (unsigned)ps.keepalives,
               (unsigned)ps.probes, (unsigned)ps.queries, (unsigned)ps.announcements,
               (unsigned)ps.offline_events, ps.alive);
        if (ms.sparse_sent || ms.sparse_received || used != MOVES || ps.quarantined) {
#else
        if (ms.sparse_sent != MOVE_RUNS/2 || ms.sparse_received != MOVE_RUNS/2 ||
            ms.sparse_saved != (MOVE_RUNS/2)*(4096-1032) || used != MOVES) {
#endif
            printf("BENCH_END node=%u nonce=%s status=FAIL reason=-54\n", id, nonce);
            return;
        }
#endif
        print_stages();
        printf("BENCH_TOTAL node=%u tx=%llu rx=%llu retries=%llu fast=%llu fragment=%llu "
               "mac_failed=%llu dropped=%llu auth_failed=%llu ctrl_wait_ms=%llu data_wait_ms=%llu "
               "feedback_late=%u feedback_matched=%u feedback_late_ack=%u feedback_late_window=%u "
               "avoided=%u credit_timing=%u avoid_tracking=%u "
               "cb_rate6=%u cb_rate24=%u cb_rate_other=%u cb_rate_unknown=%u "
               "phy_changes=%u phy_drain_wait_us=%llu phy_drain_busy=%u pending=%u "
               "min_heap=%u largest=%u min_psram=%u stack=%u loader_stack=%u\n",
               id, n.tx_frames, n.rx_frames, n.retries, n.fast_retries, n.fragment_retries,
               n.mac_failed, n.rx_dropped, n.auth_failed, (unsigned long long)control_wait,
               (unsigned long long)data_wait,
               (unsigned)(trace.feedback_retry_late_ack + trace.feedback_retry_late_window),
               (unsigned)trace.feedback_retry_ordered, (unsigned)trace.feedback_retry_late_ack,
               (unsigned)trace.feedback_retry_late_window, avoided, credit_timing, avoid_tracking,
               (unsigned)d.cb_rate6, (unsigned)d.cb_rate24, (unsigned)d.cb_rate_other,
               (unsigned)d.cb_rate_unknown, (unsigned)d.phy_changes, (unsigned long long)d.phy_drain_wait_us,
               (unsigned)d.phy_drain_busy, (unsigned)d.pending,
               min_heap, largest, min_psram, stack, loader_stack);
        for (unsigned i = 0; i < used; ++i) {
            const sample_t *r = &samples[i];
#ifdef BENCH_MIGRATION
            printf("MIG case=%s i=%u us=%lld retry=%llu\n",
                   r->name, r->index, r->us, r->retry);
#elif defined(BENCH_SNAPSHOT)
            printf("SNAP case=%s i=%u us=%lld tx=%u rx=%u retry=%llu\n",
                   r->name, r->index, r->us, r->tx, r->rx, r->retry);
#else
            printf("BENCH_SAMPLE node=%u case=%s bytes=%u ops=%u i=%u us=%lld "
                   "retry=%llu fast=%llu mac_fail=%llu busy=%llu queue_ms=%llu\n",
                   id, r->name, r->bytes, r->ops, r->index, r->us,
                   r->retry, r->fast, r->mac_fail, r->busy, r->queue);
#endif
        }
    }
    printf("BENCH_END node=%u nonce=%s status=%s reason=%d\n", id, nonce, reason ? "FAIL" : "PASS", reason);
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
    // Common interface and IO strategy in 852fe8d and V3. Do not let
    // planner geometry or differing public APIs masquerade as a regression.
    const will_code_write_options_t io_policy = {.bounce_bytes=1024, .write_quantum=4096};
    unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
    pulls = 0;
    radio_us = radio_wait_us = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (atomic_load(&aborted)) return WILL_ERR_CANCELLED;
        int64_t t = esp_timer_get_time();
        will_code_space_t *space = will_wcode_open(&manifest, io);
        int64_t open_us = esp_timer_get_time() - t;
        if (!space) return -11;
        if (!pass) {
            will_status_t rc = will_wcode_evict_page(space, image.unit.id);
            if (rc != WILL_OK && rc != WILL_ERR_NOT_FOUND) return -12;
            if (will_wcode_configure_io(space, &io_policy)) return -13;
        }
        will_code_stats_t before = will_wcode_stats(space);
        unsigned batch = pass ? SIZE : will_runtime_page_pull_batch(rt, &image);
        if (!batch || (!pass && batch != 8184)) return -32;
        if (atomic_load(&aborted)) {
            will_wcode_close(space);
            return WILL_ERR_CANCELLED;
        }
        t = esp_timer_get_time();
        int rc = will_wcode_acquire_page_async(space, WILL_CODE_BASE,
            pass ? NULL : pull, rt, batch, pass ? NULL : &bench_async);
        int64_t elapsed = esp_timer_get_time() - t;
        if (rc || fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) return -14;
        will_code_stats_t a = will_wcode_stats(space);
        record(pass ? "reopen" : "cold", WILL_CODE_SIZE, 1, index, elapsed, false);
        if (!pass) {
            if (pulls != 9 || a.downloads != 1 || a.bytes != WILL_CODE_SIZE) return -15;
        } else if (a.recovered != 1 || a.flash_hits != 1 || a.downloads || a.writes) {
            return -16;
        }
#ifdef BENCH_BASELINE_852
        const uint64_t plan_us = 0, lookup_us = 0;
        const uint64_t sectors = (a.erases - before.erases) * (WILL_CODE_SIZE / SIZE);
#else
        const uint64_t plan_us = a.plan_wait_us, lookup_us = a.lookup_us;
        const uint64_t sectors = a.erase_sector_count - before.erase_sector_count;
#endif
        if (stage_count >= sizeof stages / sizeof stages[0]) return -39;
        stages[stage_count++] = (stage_t){
            .index=index, .reopen=pass != 0, .open_us=open_us, .plan_us=plan_us, .lookup_us=lookup_us,
            .pulls=pass ? 0 : pulls, .radio_us=pass ? 0 : radio_us, .wait_us=pass ? 0 : radio_wait_us,
            .erase_us=a.erase_us-before.erase_us, .write_us=a.write_us-before.write_us,
            .verify_us=a.verify_us, .commit_us=a.commit_us-before.commit_us, .map_us=a.map_us,
            .pipeline=a.pipeline_pages, .fallback=a.pipeline_fallbacks, .bounce=a.bounce_bytes,
            .bounce_fallback=a.bounce_fallbacks, .sectors=sectors,
            .internal=a.program_internal_bytes, .external=a.program_external_bytes,
#if defined(WILL_WCODE_DMA_STATS_VERSION) && WILL_WCODE_DMA_ENABLED
            .dma_eligible=a.dma_eligible-before.dma_eligible,
            .dma_submitted=a.dma_submitted-before.dma_submitted,
            .dma_completed=a.dma_completed-before.dma_completed,
            .dma_bytes=a.dma_bytes-before.dma_bytes,
            .dma_fallback_bytes=a.dma_fallback_bytes-before.dma_fallback_bytes,
            .dma_timeouts=a.dma_timeouts-before.dma_timeouts,
            .dma_setup_failures=a.dma_setup_failures-before.dma_setup_failures,
            .dma_submit_failures=a.dma_submit_failures-before.dma_submit_failures,
            .dma_wait_us=a.dma_wait_us-before.dma_wait_us
#endif
        };
        if (pass) {
            unsigned sum = 0;
            t = esp_timer_get_time();
            for (unsigned i = 0; i < HOT; ++i) {
                if (will_wcode_acquire_page(space, WILL_CODE_BASE, NULL, NULL, SIZE)) return -17;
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
        for (unsigned i = 0; i < FETCH_RUNS; ++i) {
            if (atomic_load(&aborted)) { rc = WILL_ERR_CANCELLED; break; }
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
    for (unsigned i = 0; i != COLD && !rc; ++i) {
        if (atomic_load(&aborted)) { rc = WILL_ERR_CANCELLED; break; }
        rc = code_round(i);
    }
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
    if (++allocated_count == 1) {
        for (unsigned i = 0; i < SIZE; ++i) buf[i] = (uint8_t)(i * 31 + 17);
    } else if (will_mem_write(will_runtime_memory(rt), marker, 0, nonce, sizeof peer_nonce)) {
        finish(-36);
    }
}

/* Keep the 32-operation local batch comparable without monopolizing the
 * network owner for 200+ ms before the first measured remote request. */
static void __attribute__((unused)) local_batch(will_wdsm_memory_t *m) {
    unsigned i = local_batches++;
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

static void nonce_done(will_status_t status, void *ctx) {
    (void)ctx;
    pending = false;
    if (status) { finish(-37); return; }
    if (!memcmp(peer_nonce, nonce, sizeof peer_nonce)) {
        nonce_verified = true;
#ifdef BENCH_MIGRATION
        fetches = 2*FETCH_RUNS;
#endif
        return;
    }
    // The provider's allocation callback may not yet have initialized the
    // marker when the coordinator observes its directory commit. Retry only
    // an all-zero marker during bounded setup, never another run's nonce.
    for (unsigned i = 0; i < sizeof peer_nonce; ++i)
        if (peer_nonce[i]) { finish(-38); return; }
}

static void fetch_done(will_status_t status, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    unsigned n = fetches < FETCH_RUNS ? 4 : SIZE;
    pending = false;
    if (status || !check(n)) { finish(-5); return; }
    unsigned i = fetches++ % FETCH_RUNS;
    if (i >= WARM) record("fetch", n, 1, i-WARM, us, true);
}

#ifdef BENCH_MIGRATION
#include "../../migration/probe.h"
#endif

static uint64_t complete_at;
static void moved(will_status_t status, will_page_id_t page, void *ctx) {
    (void)ctx;
    int64_t us = esp_timer_get_time() - sent;
    pending = false;
    if (status) { finish(status); return; }
    if (page == FLAG && id == 1 && atomic_load(&loaded) == 1) { complete_at = esp_timer_get_time()/1000 + 2000; return; }
#ifdef BENCH_MIGRATION
    if (page != PAGE) { finish(-50); return; }
    migration_result(us);
    return;
#endif
    if (page != PAGE || will_mem_read(will_runtime_memory(rt), ref, 0, buf, SIZE) ||
        !check(SIZE)) { finish(-6); return; }

    if (moves >= WARM) record("move", SIZE, 1, moves-WARM, us, true);
    ++moves;
}

static bool negotiated(will_wcp_t *net, bool output) {
    will_wcp_peer_limits_t l;
    if (!will_wcp_peer_limits(net, 3-id, &l)) return false;
    if (output) {
        /* v2 encodes nominal rate as an integer; 72 denotes HT20 72.2. */
        static const unsigned mbps[] = {0, 1, 6, 24, 54, 150, 72};
        printf("BENCH_LINK node=%u frame=%u stride=%u single=%u max_message=%u "
               "compact=%u secure=%u control_phy=%u data_phy=%u control_window=%u data_window=%u "
               "rx_depth=%u timeout_ms=%u credit_wait=%u multi_rto=0 feedback_priority=0 control_guard=0 owner_prio=%u\n",
               id, (unsigned)l.frame_limit, (unsigned)l.payload_stride, (unsigned)l.single_payload,
               (unsigned)l.max_message, (unsigned)l.compact, (unsigned)l.secure,
               mbps[profile.control.phy], mbps[profile.data.phy], (unsigned)profile.control.window,
               (unsigned)profile.data.window, (unsigned)profile.rx_depth, (unsigned)profile.timeout_ms,
               (unsigned)credit_enabled, (unsigned)uxTaskPriorityGet(NULL));
    }
    return will_wcp_frame_limit(net) == EXPECT_FRAME && l.frame_limit == EXPECT_FRAME &&
        l.payload_stride == EXPECT_STRIDE && l.single_payload == EXPECT_SINGLE &&
        l.max_message == EXPECT_MESSAGE && l.compact && l.secure;
}

static bool drained(will_wcp_t *net) {
    will_wcp_espnow_diag_t d;
    will_wcp_pressure_t p;
    return will_wcp_espnow_diag_sample(&d) && will_wcp_pressure_sample(net, &p) &&
        !d.pending && !p.control_queued && !p.lane_depth[0] && !p.lane_depth[1] &&
        !p.lane_depth[2];
}

#ifdef BENCH_SNAPSHOT
#include "../../snapshot/probe.h"
#endif

static void tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)ctx;
    will_runtime_update(rt, now);
    if (finished) return;
    if (!start) start = now;
    if (now - start > 150000) { finish(-7); return; }
    if (will_runtime_state(rt) != WILL_RUNTIME_ACTIVE) {
        if (link_recorded) finish(-33); // don't mix member epochs/negotiations
        return;
    }
    if (!link_recorded) {
        if (!negotiated(net, true)) { finish(-34); return; }
        link_recorded = true;
    }
    if (complete_at) {
        if (now >= complete_at && drained(net)) {
            if (!negotiated(net, false)) finish(-34);
            else finish(0);
        }
        return;
    }
    if (pending) return;
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    if (id == 2 && allocated_count == 1 && local_batches < LOCAL_RUNS) {
#ifdef BENCH_MIGRATION
        set_source(m, 0);
        local_batches = LOCAL_RUNS;
#elif defined(BENCH_SNAPSHOT)
        if (will_mem_write(m, ref, 0, buf, SIZE)) { finish(-40); return; }
        local_batches = LOCAL_RUNS;
#else
        local_batch(m);
#endif
        return;
    }
    will_page_entry_t e, flag;
    will_gaddr_space_t *dir = will_runtime_addresses(rt);
    if (will_gaddr_query(dir, PAGE, &e) || will_gaddr_query(dir, FLAG, &flag)) return;
    pending = true;
    will_wcp_stats(net, &txn);
    will_status_t rc;
    sent = esp_timer_get_time();
    if (id == 2 && allocated_count < 2) {
        rc = will_mem_alloc(m, allocated_count ? sizeof peer_nonce : SIZE,
                            &allocated, 5000, alloc_done, NULL);
    } else if (id == 1 && flag.owner == 2 && !nonce_verified) {
        if (!nonce_wait_start) nonce_wait_start = now;
        if (now - nonce_wait_start > 5000) { finish(-38); return; }
        memset(peer_nonce, 0, sizeof peer_nonce);
        rc = will_mem_fetch(m, marker, 0, peer_nonce, sizeof peer_nonce, 5000, nonce_done, NULL);
#ifdef BENCH_SNAPSHOT
    } else if (allocated_count == 2 || nonce_verified) {
        pending = false;
        if (e.owner != 2 || e.ownership != 1) { finish(-43); return; }
        if (id == 2) {
            if (flag.owner == 1) complete_at = now + 2000;
            return;
        }
        pending = true;
        if (turn < 2*(PAIRS+SKIP)) {
            if (snapshot_start(m)) finish(-44);
        } else {
            atomic_store(&loaded, 1);
            if (used != 2*PAIRS || will_mem_acquire(m, marker, 5000, moved, NULL))
                finish(-45);
        }
        return;
#endif
    } else if (id == 1 && nonce_verified && flag.owner == 2 && fetches < 2*FETCH_RUNS) {
        unsigned n = fetches < FETCH_RUNS ? 4 : SIZE;
        memset(buf, 0, n);
        sent = esp_timer_get_time();
        rc = will_mem_fetch(m, ref, 0, buf, n, 5000, fetch_done, NULL);
    } else if (moves < MOVE_RUNS && (id == 2 || fetches == 2*FETCH_RUNS) &&
               e.state == WILL_PAGE_OWNED && e.owner == 3-id &&
               e.ownership == 2*moves + id) {
        memset(buf, 0, SIZE);
        sent = esp_timer_get_time();
        rc = will_mem_acquire(m, ref, 5000, moved, NULL);
    } else if (id == 1 && e.owner == 2 && moves == MOVE_RUNS &&
               (e.ownership == 2*MOVE_RUNS+1 || launched)) {
#ifdef BENCH_MIGRATION
        atomic_store(&loaded, 1);
        launched = true;
#endif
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
        rc = will_mem_acquire(m, marker, 5000, moved, NULL);
    } else {
        pending = false;
        if (id == 2 && moves == MOVE_RUNS && flag.owner == 1) complete_at = now + 2000;
        return;
    }
    if (rc != WILL_OK) {
        pending = false;
        if (rc != WILL_ERR_BUSY) finish(rc);
    }
}


static void print_profile(bool begin) {
    printf("BENCH_%s node=%u version=2%s%s idf=%s source=%s sdk=%s sdkconfig=%s "
           "suite=%s firmware=%s app=%s count=%u warm=%u moves=%u cold=%u mode=%s channel=%u master=1 frame=%u\n",
           begin ? "BEGIN" : "READY", id, begin ? " nonce=" : "", begin ? nonce : "",
           esp_get_idf_version(), BENCH_SOURCE, BENCH_SDK_HASH, BENCH_SDKCONFIG_HASH,
           BENCH_SUITE_HASH, BENCH_FIRMWARE_HASH, app_hash, COUNT, WARM, MOVES, COLD, mode,
           BENCH_CHANNEL, EXPECT_FRAME);
    fflush(stdout);
}

/* One complete command per boot. No NVS, Wi-Fi, erase, install or task
 * initialization before the human/collector explicitly arms this boot. */
static void wait_run(void) {
    bench_run_command_t parser = {0};
    int64_t next = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now >= next) { print_profile(false); next = now + 1000000; }
        int c = getchar();
        if (c == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (bench_run_feed(&parser, c, nonce)) return;
    }
}

/* Use the same resolution/deployment helpers as firmware/main/app_main.c.
 * Reject non-default build overrides instead of silently hiding them. */
static bool fixed_profile(void) {
    will_net_profile_t inherit = {0};
    const will_net_profile_t required = {
        .control = {WILL_NET_11G_24M, 2}, .data = {WILL_NET_11G_24M, 4},
        .rx_depth = 16, .timeout_ms = 1000
    };
    will_net_profile_t resolved;
    if (!will_net_profile_resolve(&inherit, &resolved) ||
#ifdef BENCH_MIGRATION
        resolved.control.phy != resolved.data.phy ||
        (resolved.control.phy != WILL_NET_HT40_150M &&
         resolved.control.phy != WILL_NET_HT20_72M2 &&
         resolved.control.phy != WILL_NET_11G_24M) ||
#else
        resolved.control.phy != required.control.phy || resolved.data.phy != required.data.phy ||
#endif
        resolved.control.window != required.control.window || resolved.data.window != required.data.window ||
        resolved.rx_depth != required.rx_depth || resolved.timeout_ms != required.timeout_ms ||
        !will_net_profile_resolve(&resolved, &profile))
        return false;
#if defined(CONFIG_WILL_NET_LEGACY_CREDIT_POLL) && CONFIG_WILL_NET_LEGACY_CREDIT_POLL
    const bool default_credit = false;
#else
    const bool default_credit = true;
#endif
#if defined(CONFIG_WILL_NET_MULTI_RTO) && CONFIG_WILL_NET_MULTI_RTO
    return false;
#endif
    credit_enabled = will_net_credit_deployment(&profile, WILL_ESPNOW_PHY_PROFILE,
        false, default_credit, false);
    return credit_enabled;
}

static void bench_owner(void *arg) {
    (void)arg;
    static will_wcp_espnow_config_t radio = {
        .channel = BENCH_CHANNEL, .pmk = BENCH_PMK, .secure = true, .peer_count = 1,
        .phy_policy = WILL_ESPNOW_PHY_PROFILE
    };
    radio.profile = profile;
    will_wcp_config_t net = {
        .local_id = BENCH_NODE, .secure = true, .credit_wait = credit_enabled, .frame_limit = EXPECT_FRAME,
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
    if (will_wcp_espnow_next_epoch(id, &net.epoch) != ESP_OK) { finish(-23); goto halted; }
    samples = heap_caps_calloc(CAPACITY, sizeof(*samples), MALLOC_CAP_SPIRAM);
    if (!samples) { finish(-24); goto halted; }
    will_runtime_code_t blob = {.id = 7, .size = WILL_CODE_SIZE};
    if (id == 2) {
        // RV32 addi a0,a0,1; ret. The remaining bytes exercise the entire negotiated page transfer.
        uint32_t *words = heap_caps_malloc(WILL_CODE_SIZE, MALLOC_CAP_SPIRAM);
        if (!words) { finish(-25); goto halted; }
        for (unsigned i = 0; i < WILL_CODE_SIZE / 4; ++i) words[i] = 0x00000013;
        words[0] = 0x00150513;
        words[1] = 0x00008067;
        blob.bytes = (void *)words;
    }
    const will_runtime_config_t config = {
        .network = net, .master = 1, .roster = 3,
        .base = BASE, .page_size = SIZE, .job_priority = 3, .pages = &manifest,
        .images = id == 2 ? &blob : NULL, .image_count = id == 2,
#ifdef BENCH_PEER
        .peer_pages = true,
#endif

    };
    rt = will_runtime_open(&config);
    if (!rt || !will_wcp_trace_attach(will_runtime_transport(rt), &trace)) {
        finish(-26);
        goto halted;
    }
    while (will_wcp_espnow_step(will_runtime_transport(rt), tick, NULL)) {}
    finish(-9);
halted:
    // Keep runtime and its borrowed config alive if a loader is still blocked.
    for (;;) vTaskDelay(portMAX_DELAY);
}

void app_main(void) {
    _Static_assert(sizeof((uint8_t[])MAC_1) == 6 && sizeof((uint8_t[])MAC_2) == 6 &&
                   sizeof((uint8_t[])BENCH_PMK) == 16 && sizeof((uint8_t[])BENCH_LMK) == 16,
                   "Specify both STA MACs and keys in pair.h");
    // The secondary USB Serial/JTAG console can print but cannot receive
    // stdin. Refuse stale UART-primary sdkconfig before accepting RUN.
#if !defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) || !CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    puts("benchmark requires USB Serial/JTAG primary console for RUN");
    return;
#endif
    const esp_app_desc_t *desc = esp_app_get_description();
    if (!desc || BENCH_CHANNEL < 1 || BENCH_CHANNEL > 13 || !fixed_profile()) {
        puts("benchmark refuses incompatible fixed-PHY profile");
        return;
    }
    for (unsigned i = 0; i < sizeof desc->app_elf_sha256; ++i)
        snprintf(app_hash + 2*i, 3, "%02x", (unsigned)desc->app_elf_sha256[i]);
    wait_run();
    print_profile(true);
    if (xTaskCreate(bench_owner, "bench_owner", 8192, NULL, OWNER_PRIORITY, NULL) != pdPASS)
        finish(-35);
}
