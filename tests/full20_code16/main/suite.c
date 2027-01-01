// Dual-C61 benchmark v2. The owner runs the memory state machine.
// After migration, the loader owns the sample buffer until atomic handoff.
#include "pair.h"
#include "bench_identity.h"
#include "run_command.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "esp_system.h"
#include "willos/runtime/transport.h"
#include "willos/runtime/access.h"
#include "willos/wcode/mapping.h"
#include "esp_mmu_map.h"
#include "hal/mmu_ll.h"
#include "soc/ext_mem_defs.h"
#include "esp_psram.h"
#include "esp_flash.h"
#include "esp_partition.h"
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
       WARM = 0, COUNT = 0, MOVES = 0, COLD = 3, HOT = 1000, OWNER_PRIORITY = 5,
       EXPECT_FRAME = 1470, EXPECT_STRIDE = 1438, EXPECT_SINGLE = 1442,
       EXPECT_MESSAGE = 8192 };
static char nonce[33], app_hash[65];
static will_net_profile_t profile;
static bool credit_enabled, link_recorded;
static unsigned test_phy_selection;
static unsigned test_scratch_slot;
static const will_net_phy_t test_profiles[] = { [6]=WILL_NET_HT20_72M2 };
static const char *const mode = BENCH_FULL ? "full" : "network";
static const will_mem_ref_t marker = {BASE + FLAG * SIZE, 1};
static uint8_t peer_nonce[32];
static uint64_t nonce_wait_start;
static bool nonce_verified;
#include "mmu16_vectors.inc"
static will_runtime_t *rt;

static const unsigned id = BENCH_NODE;
#if BENCH_NODE == 1
static const uint8_t expected_self[6] __attribute__((used,retain)) = MAC_1;
static const uint8_t expected_peer[6] __attribute__((used,retain)) = MAC_2;
#else
static const uint8_t expected_self[6] __attribute__((used,retain)) = MAC_2;
static const uint8_t expected_peer[6] __attribute__((used,retain)) = MAC_1;
#endif
static __attribute__((noinline,noipa)) void bind_peer(uint8_t *out,const uint8_t *in) {
    memcpy(out,in,6);
}
static unsigned allocated_count;
static bool finished, pending, launched;
static atomic_int loaded;
static atomic_bool aborted;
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
enum { CAPACITY = 3 * COLD };
_Static_assert(BENCH_FULL,"This is the explicitly authorized code-only full20 fixture");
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

static void print_scratch_budget(void);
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
        printf("CODE_PHY width=20 cb_mcs7_sgi=%u rx_ht20_sgi7=%u rx_ht40_sgi7=%u\n",
            (unsigned)d.cb_mcs7_sgi,(unsigned)d.rx_ht20_sgi7,(unsigned)d.rx_ht40_sgi7);
        if (d.cb_mcs7_sgi!=n.tx_frames || !d.rx_ht20_sgi7 || d.rx_ht40_sgi7 ||
            (id==1 && !nonce_verified)) {
            printf("BENCH_END node=%u nonce=%s status=FAIL reason=-57\n",id,nonce);return;
        }
        will_wdsm_stats_t ms; will_wdsm_stats(will_runtime_memory(rt),&ms);
        will_wdsm_peer_stats_t ps;
        if (!will_wdsm_peer_stats(will_runtime_memory(rt), &ps) || ms.sparse_sent ||
            ms.sparse_received || ps.waiting || ps.frozen || ps.quarantined ||
            used != (id==1 ? CAPACITY : 0)) {
            printf("BENCH_END node=%u nonce=%s status=FAIL reason=-56\n",id,nonce);return;
        }
        printf("PEER_TOTAL acquired=%llu data_tx=%llu published=%llu taken=%llu redirects=%llu "
               "frozen_retries=%llu waiting=%u frozen=%u quarantined=%u online=%u "
               "beacons=%u keepalives=%u probes=%u queries=%u announcements=%u offline_events=%u alive=%u\n",
               ps.acquired,ps.data_tx,ps.published,ps.taken,ps.redirects,ps.frozen_retries,
               ps.waiting,ps.frozen,ps.quarantined,ps.online,(unsigned)ps.beacons,(unsigned)ps.keepalives,
               (unsigned)ps.probes,(unsigned)ps.queries,(unsigned)ps.announcements,
               (unsigned)ps.offline_events,ps.alive);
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
    print_scratch_budget();
    printf("BENCH_END node=%u nonce=%s status=%s reason=%d\n", id, nonce, reason ? "FAIL" : "PASS", reason);
}

enum { SCRATCH_SIZE=0x100000 };
#define SCRATCH_PA 0x500000u
static const esp_partition_t *scratch;
static bool scratch_ready;
static unsigned scratch_erased_sectors;
static size_t scratch_written_bytes;
static bool (*raw_write)(void *, unsigned, const void *, size_t);
static bool (*raw_erase)(void *, unsigned, size_t);
static bool scratch_blank(void) {
    if (!scratch) return false;
    static uint8_t verify_blank[1024];
    for (unsigned off=0;off<SCRATCH_SIZE;off+=sizeof verify_blank) {
        if (esp_partition_read(scratch,off,verify_blank,sizeof verify_blank)!=ESP_OK) return false;
        for(unsigned i=0;i<sizeof verify_blank;++i)if(verify_blank[i]!=255)return false;
    }
    return true;
}
static bool register_scratch(void) {
    if(BENCH_NODE!=1 || test_scratch_slot!=2 || test_phy_selection!=6) return false;
    if(scratch_ready) return true;
    if(scratch) return false;  /* failed opening is not reusable */
    /* This exact namespace/range is independently blank-verified on both
       boards. The existing production will_code16 is never written. */
    if(esp_partition_register_external(NULL,SCRATCH_PA,SCRATCH_SIZE,
        "will_bench16",ESP_PARTITION_TYPE_DATA,0x40,&scratch)!=ESP_OK ||
        !scratch || scratch->address!=SCRATCH_PA || scratch->size!=SCRATCH_SIZE ||
        scratch->erase_size!=4096 || scratch->encrypted || scratch->readonly ||
        scratch->type!=ESP_PARTITION_TYPE_DATA || scratch->subtype!=0x40 ||
        strcmp(scratch->label,"will_bench16")) return false;
    if(!scratch_blank())return false;
    scratch_ready=true;
    return true;
}
static bool allowed_range(void *ctx,unsigned off,size_t n) {
    return scratch_ready && ctx && ((will_port_store_t *)ctx)->partition==scratch &&
        n && off>=0x2000u && off<0x24000u && n<=0x24000u-off;
}
static bool budget_write(void *ctx,unsigned off,const void *buf,size_t n) {
    /* Provider XIP must not program anything, even if a bug tries to. */
    if(BENCH_NODE!=1 || !allowed_range(ctx,off,n) || n>74412u-scratch_written_bytes)return false;
    scratch_written_bytes+=n;
    return raw_write(ctx,off,buf,n);
}
static bool budget_erase(void *ctx,unsigned off,size_t n) {
    if(BENCH_NODE!=1 || !allowed_range(ctx,off,n) || off%4096 || n%4096 ||
       n/4096>22u-scratch_erased_sectors)return false;
    scratch_erased_sectors+=(unsigned)(n/4096);
    return raw_erase(ctx,off,n);
}
/* No cache is mounted on the provider. The requester reserves the legacy index
 * area read-only, but mutating wrappers enforce exact user-approved 136KiB range
 * and the tighter 22 sector / 74412 B budget for these nine samples. */
static bool scratch_backend(will_port_store_t *store,will_code_backend_t *io) {
    if(!register_scratch() || !will_wcode_flash_explicit_backend(store,io,3) || io->ctx!=store)return false;
    /* The existing backend only selected the standard partition above.
       Before any IO, bind its read/map/write/erase to our validated object. */
    store->partition=scratch;
    raw_write=io->write;raw_erase=io->erase;
    if(!raw_write || !raw_erase)return false;
    io->write=budget_write;io->erase=budget_erase;return true;
}
static void print_scratch_budget(void) {
    printf("HIST_SCRATCH node=%u start=%08x length=%x erase_sectors=%u program_bytes=%u\n",
        id,SCRATCH_PA,SCRATCH_SIZE,scratch_erased_sectors,(unsigned)scratch_written_bytes);
}
static bool probe_code(uintptr_t va,unsigned *pa) {
    esp_paddr_t actual; mmu_target_t target;
    if(esp_mmu_vaddr_to_paddr((void*)va,&actual,&target)!=ESP_OK ||
       target!=MMU_TARGET_FLASH0 || actual<0x510000u || actual>=0x51c000u ||
       actual%WILL_CODE_SIZE) return false;
    *pa=actual;
    return true;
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
    if (!scratch_backend(&store,&io) ||
        store.partition->address != SCRATCH_PA || store.partition->size != 0x100000)
        return -10;
    // Common interface and IO strategy in 852fe8d and V3. Do not let
    // planner geometry or differing public APIs masquerade as a regression.
    const will_code_write_options_t io_policy = {.bounce_bytes=1024, .write_quantum=4096};
    unsigned (*fn)(unsigned) = (void *)WILL_CODE_BASE;
    pulls = 0;
    unsigned cold_erases=0; size_t cold_writes=0;
    radio_us = radio_wait_us = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (atomic_load(&aborted)) return WILL_ERR_CANCELLED;
        int64_t t = esp_timer_get_time();
        will_code_space_t *space = will_wcode_open(&manifest, io);
        int64_t open_us = esp_timer_get_time() - t;
        if (!space) return -11;
        if (!pass) {
            will_code_stats_t initial=will_wcode_stats(space);
            int64_t prep_t=esp_timer_get_time();
            will_status_t rc = will_wcode_evict_page(space, image.unit.id);
            int64_t prep_us=esp_timer_get_time()-prep_t;
            if (rc != WILL_OK && rc != WILL_ERR_NOT_FOUND) return -12;
            will_code_stats_t prep=will_wcode_stats(space);
            printf("MMU_COLD_PREP i=%u recovered=%llu evict_rc=%d prep_us=%lld commit_us=%llu\n",
                index,initial.recovered,(int)rc,(long long)prep_us,prep.commit_us-initial.commit_us);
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
        unsigned actual_pa;
        if (rc || !probe_code(WILL_CODE_BASE,&actual_pa) || fn(41) != 42 || will_wcode_release_page(space, WILL_CODE_BASE)) return -14;
        printf("MMU_MAP case=%s i=%u va=%08lx pa=%08x page=%u table=%lu PASS\n",
            pass?"reopen":"cold",index,(unsigned long)WILL_CODE_BASE,actual_pa,
            (unsigned)mmu_ll_get_page_size(0),(unsigned long)mmu_ll_get_entry_id(0,WILL_CODE_BASE));
        will_code_stats_t a = will_wcode_stats(space);
        record(pass ? "reopen" : "cold", WILL_CODE_SIZE, 1, index, elapsed, false);
        if (!pass) {
            if (pulls != 3 || a.downloads != 1 || a.bytes != image.unit.byte_size || a.flash_hits) return -15;
            printf("MMU_COLD_PROOF i=%u downloads=%llu bytes=%llu pulls=%u flash_hits=%llu PASS\n",index,a.downloads,a.bytes,pulls,a.flash_hits);
        } else if (a.recovered < 1 || a.flash_hits != 1 || a.downloads || a.writes) {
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
            if (scratch_erased_sectors!=cold_erases || scratch_written_bytes!=cold_writes)
                return -101; /* no programming during reopen or hot */
            printf("CODE_READONLY i=%u erases=%u program=%u PASS\n",index,
                scratch_erased_sectors,(unsigned)scratch_written_bytes);
        }
        if (will_wcode_close(space)) return -20;
        if (!pass) {cold_erases=scratch_erased_sectors; cold_writes=scratch_written_bytes;}
        else if (scratch_erased_sectors!=cold_erases || scratch_written_bytes!=cold_writes) return -102;
    }
    return 0;
}

static void loader(void *arg) {
    (void)arg;
    int rc=0;
    for(unsigned i=0;i<COLD && !rc;++i) rc=code_round(i);
    loader_stack=uxTaskGetStackHighWaterMark(NULL);
    atomic_store(&loaded, rc ? -abs(rc) : 1);
    vTaskDelete(NULL);
}
static void alloc_done(will_status_t status,will_page_id_t page,void *ctx) {
    (void)ctx; pending=false;
    if(status || page!=PAGE+allocated_count){finish(-1);return;}
    if(++allocated_count==2 && will_mem_write(will_runtime_memory(rt),marker,0,nonce,sizeof peer_nonce))
        finish(-36);
}
static void nonce_done(will_status_t status,void *ctx) {
    (void)ctx; pending=false;
    if(status){finish(-37);return;}
    if(!memcmp(peer_nonce,nonce,sizeof peer_nonce)){nonce_verified=true;return;}
    for(unsigned i=0;i<sizeof peer_nonce;++i)if(peer_nonce[i]){finish(-38);return;}
}
static uint64_t complete_at;
static void moved(will_status_t status,will_page_id_t page,void *ctx) {
    (void)ctx; pending=false;
    if(status || page!=FLAG || id!=1 || atomic_load(&loaded)!=1 ||
       will_mem_read(will_runtime_memory(rt),marker,0,peer_nonce,sizeof peer_nonce) ||
       memcmp(peer_nonce,nonce,sizeof peer_nonce)){finish(-6);return;}
    complete_at=esp_timer_get_time()/1000+2000;
}
static bool negotiated(will_wcp_t *net, bool output) {
    will_wcp_peer_limits_t l;
    if (!will_wcp_peer_limits(net, 3-id, &l)) return false;
    if (output) {
        static const unsigned mbps[] = {0,1,6,24,54,150,72};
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

static void tick(will_wcp_t *net,uint64_t now,void *ctx) {
    (void)ctx; will_runtime_update(rt,now);
    if(finished)return;
    if(!start)start=now;
    if(now-start>90000){finish(-7);return;}
    if(will_runtime_state(rt)!=WILL_RUNTIME_ACTIVE){if(link_recorded)finish(-33);return;}
    if(!link_recorded){
        if(!negotiated(net,true) || !will_mem_peer_pipeline(will_runtime_memory(rt),true) ||
           !will_wcp_taken_ack_enabled(net,3-id)){finish(-34);return;}
        link_recorded=true;
    }
    if(complete_at){
        if(now>=complete_at && drained(net))finish(negotiated(net,false)?0:-34);
        return;
    }
    if(pending)return;
    will_wdsm_memory_t *m=will_runtime_memory(rt);
    will_page_entry_t flag;
    if(will_gaddr_query(will_runtime_addresses(rt),FLAG,&flag))return;
    will_status_t rc; pending=true;
    if(id==2 && allocated_count<2) {
        rc=will_mem_alloc(m,allocated_count?sizeof peer_nonce:SIZE,&allocated,5000,alloc_done,NULL);
    } else if(id==1 && flag.owner==2 && !nonce_verified) {
        if(!nonce_wait_start)nonce_wait_start=now;
        if(now-nonce_wait_start>5000){finish(-38);return;}
        memset(peer_nonce,0,sizeof peer_nonce);
        rc=will_mem_fetch(m,marker,0,peer_nonce,sizeof peer_nonce,5000,nonce_done,NULL);
    } else if(id==1 && nonce_verified && flag.owner==2){
        if(!launched){
            launched=true;
            if(xTaskCreate(loader,"perf_code",18432,NULL,3,NULL)!=pdPASS){finish(-8);return;}
        }
        int result=atomic_load(&loaded);
        if(result<=0){pending=false;if(result<0)finish(result);return;}
        rc=will_mem_acquire(m,marker,5000,moved,NULL);
    } else {
        pending=false;
        if(id==2 && flag.owner==1) complete_at=now+2000;
        return;
    }
    if(rc!=WILL_OK){pending=false;if(rc!=WILL_ERR_BUSY)finish(rc);}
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
    bench_full_run_command_t parser = {0};
    int64_t next = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now >= next) {
            printf("CODE16_READY_GEOMETRY config=%u hardware=%u entries=%u\n",
               (unsigned)CONFIG_MMU_PAGE_SIZE,(unsigned)mmu_ll_get_page_size(0),(unsigned)SOC_MMU_ENTRY_NUM);
            printf("CODE16_ARM_GATE node=%u blank_required=%u manual=1\n",id,id==1);
            print_profile(false); next = now + 1000000;
        }
        int c = getchar();
        if (c == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (bench_full_run_feed(&parser, c, nonce, &test_phy_selection, &test_scratch_slot)) return;
    }
}

/* Use the same resolution/deployment helpers as firmware/main/app_main.c.
 * Reject non-default build overrides instead of silently hiding them. */
static bool fixed_profile(void) {
    will_net_profile_t inherit = {0};
    const will_net_profile_t required = {
        .control = {WILL_NET_HT20_72M2, 2}, .data = {WILL_NET_HT20_72M2, 4},
        .rx_depth = 16, .timeout_ms = 1000
    };
    will_net_profile_t resolved;
#ifdef BENCH_MIGRATION
    will_net_pair_defaults(&inherit, 1, BENCH_CHANNEL, false);
#endif
    if (!will_net_profile_resolve(&inherit, &resolved) ||
#ifdef BENCH_MIGRATION
        resolved.control.phy != resolved.data.phy ||
        (resolved.control.phy != WILL_NET_HT40_150M && resolved.control.phy != WILL_NET_11G_24M) ||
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
    if(id==1 && (!scratch_ready || !scratch_blank())){finish(-104);goto halted;}
    static will_wcp_espnow_config_t radio = {
        .channel = BENCH_CHANNEL, .pmk = BENCH_PMK, .secure = true, .peer_count = 1,
        .phy_policy = WILL_ESPNOW_PHY_PROFILE
    };
    radio.profile = profile;
    will_wcp_config_t net = {
        .local_id = BENCH_NODE, .secure = true, .credit_wait = credit_enabled, .frame_limit = EXPECT_FRAME,
        .peer_count = 1, .p2p_taken_ack = true,
        .peers = {{.id = 3-BENCH_NODE, .encrypted = true, .lmk = BENCH_LMK,
        }}
    };
    bind_peer(net.peers[0].mac,expected_peer);
    radio.peers[0] = net.peers[0];
    net.transport = will_wcp_espnow_transport(&radio);
    /* Ephemeral session epoch; this benchmark does not touch NVS. Pair keys
       are newly generated for this isolated App and human RUN nonce is unique. */
    char epoch_hex[17];memcpy(epoch_hex,nonce,16);epoch_hex[16]=0;
    net.epoch=(strtoull(epoch_hex,NULL,16)&UINT64_C(0x7ffffffffffffffc))+id;
    samples = heap_caps_calloc(CAPACITY, sizeof(*samples), MALLOC_CAP_SPIRAM);
    if (!samples) { finish(-24); goto halted; }
    will_runtime_code_t blobs[3]={0};
#if BENCH_NODE == 2
    const uint8_t *srcs[]={image_1,image_2,image_3};
    for(unsigned i=0;i<3;i++) {
        blobs[i]=(will_runtime_code_t){.id=i+1,.size=vectors[i].unit.byte_size,.bytes=srcs[i]};
    }
#endif
    const will_runtime_config_t config = {
        .network = net, .master = 1, .roster = 3,
        .base = BASE, .page_size = SIZE, .job_priority = 3, .pages = &manifest,
        .images = id == 2 ? blobs : NULL, .image_count = id == 2 ? 3 : 0,
        .peer_pages=true,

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
        puts("benchmark refuses incompatible fixed HT20 72.2 profile");
        return;
    }
    for (unsigned i = 0; i < sizeof desc->app_elf_sha256; ++i)
        snprintf(app_hash + 2*i, 3, "%02x", (unsigned)desc->app_elf_sha256[i]);
    uint8_t own[6];
    if(esp_read_mac(own,ESP_MAC_WIFI_STA)!=ESP_OK||memcmp(own,expected_self,6)) {puts("MMU_WRONG_BOARD");return;}
    _Static_assert(CONFIG_MMU_PAGE_SIZE == 16384 && WILL_CODE_SIZE==16384,"real 16KiB test");
    if(mmu_ll_get_page_size(0)!=MMU_PAGE_16KB || esp_psram_get_size()!=0x200000) {
        puts("CODE16_GEOMETRY_REFUSED"); return;
    }
    printf("CODE16_READY_GEOMETRY config=%u hardware=%u entries=%u\n",
       (unsigned)CONFIG_MMU_PAGE_SIZE,(unsigned)mmu_ll_get_page_size(0),(unsigned)SOC_MMU_ENTRY_NUM);
    test_phy_selection=6;test_scratch_slot=2;
    if(id==1 && !register_scratch()) {
        for (;;) { puts("CODE16_CONSUMED_OR_UNAVAILABLE manual=1 run_disabled=1 cache_writes=0");
            vTaskDelay(pdMS_TO_TICKS(1000)); }
    }
    printf("CODE16_ARM_GATE node=%u blank_required=%u manual=1\n",id,id==1);
    wait_run();
    print_profile(true);
    printf("MMU_GEOMETRY config=%u hardware=%u entries=%u phys_pages=%u low=%08lx high=%08lx psram=%u\n",
        (unsigned)CONFIG_MMU_PAGE_SIZE,(unsigned)mmu_ll_get_page_size(0),(unsigned)SOC_MMU_ENTRY_NUM,
        (unsigned)SOC_MMU_MAX_PADDR_PAGE_NUM,(unsigned long)SOC_IRAM0_CACHE_ADDRESS_LOW,
        (unsigned long)SOC_IRAM0_CACHE_ADDRESS_HIGH,(unsigned)esp_psram_get_size());
    profile.control.phy=profile.data.phy=test_profiles[test_phy_selection];
    will_net_profile_t resolved;
    if(!will_net_profile_resolve(&profile,&resolved)||
       !will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,true,true)) {
        printf("BENCH_END node=%u nonce=%s status=FAIL reason=-58\n",id,nonce);return;
    }
    profile=resolved;credit_enabled=true;
    printf("CODE16_RUN role=%u phy_selector=%u write_min=%08x write_end=%08x erase_max=%u program_max=%u\n",
        id,test_phy_selection,id==1?0x502000u:0u,id==1?0x524000u:0u,id==1?22u:0u,id==1?74412u:0u);
    if (xTaskCreate(bench_owner, "bench_owner", 16384, NULL, OWNER_PRIORITY, NULL) != pdPASS)
        finish(-35);
}
