#define _POSIX_C_SOURCE 200809L
#include "willos/wcode/pages.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { P = WILL_CODE_SIZE, B = WILL_CODE_BASE };
static uint8_t flash[16 * P], image[P];
static unsigned clock_reads, data_reads, maps, pulls, plans, mapped_offset;
static bool mapped;

/* Count actual calls to the production host clock, not estimated overhead.
 * The synthetic increment also makes slow-path telemetry deterministic. */
int __wrap_clock_gettime(clockid_t clock, struct timespec *ts) {
    assert(clock == CLOCK_MONOTONIC);
    ++clock_reads;
    ts->tv_sec = clock_reads / 1000000u;
    ts->tv_nsec = (clock_reads % 1000000u) * 1000u;
    return 0;
}
static bool rd(void *ctx, unsigned off, void *b, size_t n) {
    (void)ctx;
    assert(off <= sizeof flash && n <= sizeof flash - off);
    if (off >= P) ++data_reads;
    memcpy(b, flash + off, n);
    return true;
}
static bool wr(void *ctx, unsigned off, const void *b, size_t n) {
    (void)ctx;
    assert(off <= sizeof flash && n <= sizeof flash - off);
    for (size_t i = 0; i < n; ++i)
        assert((flash[off+i] & ((const uint8_t *)b)[i]) ==
               ((const uint8_t *)b)[i]);
    memcpy(flash + off, b, n);
    return true;
}
static bool erase(void *ctx, unsigned off, size_t n) {
    (void)ctx;
    assert(off <= sizeof flash && n <= sizeof flash - off);
    memset(flash + off, 0xff, n);
    return true;
}
static bool map_rx(void *ctx, unsigned off, uintptr_t va) {
    (void)ctx;
    assert(!mapped && va == B && off >= P && off + P <= sizeof flash);
    assert(!memcmp(flash + off, image, P));
    mapped = true;
    mapped_offset = off;
    ++maps;
    return true;
}
static bool unmap(void *ctx, uintptr_t va) {
    (void)ctx;
    assert(mapped && va == B);
    mapped = false;
    return true;
}
static will_status_t pull(void *ctx, const will_code_page_t *p, unsigned off,
                          void *b, unsigned n) {
    (void)ctx;
    assert(p->unit.id == 1 && n && off + n <= p->unit.byte_size);
    ++pulls;
    memcpy(b, image + off, n);
    return WILL_OK;
}
static will_code_pull_plan_t planner(void *ctx, const will_code_page_t *p,
                                     bool enable) {
    (void)ctx;
    assert(enable && p->unit.id == 1);
    ++plans;
    return (will_code_pull_plan_t){.batch = 4096};
}
int main(void) {
    memset(flash, 0xff, sizeof flash);
    memcpy(image, "will", 4);
    will_code_page_t page = {
        .unit = {.id = 1, .provider = 2, .abi = 1, .version = 1,
                 .logical_address = B, .byte_size = 4}
    };
    SHA256(image, sizeof image, page.unit.sha256);
    const will_code_manifest_t manifest = {.pages = &page, .count = 1};
    const will_code_backend_t io = {NULL, rd, wr, erase, map_rx, unmap, 1, NULL, NULL};
    const will_wcode_loader_config_t config = {.pull = pull, .planner = planner};
    const will_wcode_loader_config_t offline = {0};
    const will_code_pull_plan_t plan = {.batch = 4096};
    will_code_space_t *s = will_wcode_open(&manifest, io);
    assert(s);
    assert(will_wcode_acquire_lazy(s, B, &config) == WILL_OK);
    assert(will_wcode_release_page(s, B) == WILL_OK);
    const will_code_stats_t cold = will_wcode_stats(s);
    assert(cold.lookup_us > 0 && cold.fault_total_us > 0 &&
           cold.verify_us > 0 && cold.plan_wait_us > 0 && cold.downloads == 1);
    assert(pulls == 1 && plans == 1 && clock_reads > 0 && maps == 1);
    const unsigned reads = data_reads, times = clock_reads;
    for (unsigned i = 0; i < 100; ++i) {
        assert(will_wcode_acquire_lazy(s, B+1, &config) == WILL_OK);
        assert(will_wcode_release_page(s, B) == WILL_OK);
        assert(will_wcode_acquire_page(s, B, NULL, NULL, 4096) == WILL_OK);
        assert(will_wcode_release_page(s, B) == WILL_OK);
        assert(will_wcode_acquire_page_async(s, B, NULL, NULL, 4096, NULL) == WILL_OK);
        assert(will_wcode_release_page(s, B) == WILL_OK);
        assert(will_wcode_acquire_page_planned(s, B, NULL, NULL, &plan, NULL) == WILL_OK);
        assert(will_wcode_release_page(s, B) == WILL_OK);
    }
    will_code_stats_t hot = will_wcode_stats(s);
    assert(clock_reads == times && data_reads == reads &&
           pulls == 1 && plans == 1 && maps == 1);
    assert(hot.mapping_hits == cold.mapping_hits + 400 &&
           hot.lookup_us == cold.lookup_us && hot.fault_total_us == cold.fault_total_us &&
           hot.verify_us == cold.verify_us && hot.plan_wait_us == cold.plan_wait_us);
    /* Neither invalid fixed plans nor changed manifest identity become
     * successful cache hits, even though this address is already mapped. */
    assert(will_wcode_acquire_page(s, B, NULL, NULL, 0) == WILL_ERR_INVALID);
    assert(will_wcode_release_page(s, B) == WILL_ERR_INVALID);
    page.layout[0] ^= 1;
    assert(will_wcode_acquire_lazy(s, B, &offline) == WILL_ERR_OFFLINE);
    page.layout[0] ^= 1;
    assert(will_wcode_stats(s).mapping_hits == hot.mapping_hits);
    /* An unmapped hit pays normal mapping telemetry; it is not the fast path. */
    assert(will_wcode_unmap_idle(s) == WILL_OK);
    unsigned before_remap = clock_reads;
    assert(will_wcode_acquire_lazy(s, B, &offline) == WILL_OK);
    assert(will_wcode_release_page(s, B) == WILL_OK);
    assert(clock_reads > before_remap && maps == 2);
    assert(will_wcode_close(s) == WILL_OK);
    /* A reopened page must reverify flash; tampering must not become a
     * verified mapped hit merely because the prior loader mapped this page. */
    flash[mapped_offset] ^= 1;
    s = will_wcode_open(&manifest, io);
    assert(s);
    unsigned before_reads = data_reads, before_clock = clock_reads;
    assert(will_wcode_acquire_lazy(s, B, &offline) == WILL_ERR_OFFLINE);
    const will_code_stats_t corrupt = will_wcode_stats(s);
    assert(clock_reads > before_clock && data_reads > before_reads &&
           corrupt.verify_us > 0 && corrupt.corrupt == 1 &&
           corrupt.fault_total_us > 0 && !corrupt.mapping_hits && maps == 2);
    assert(will_wcode_close(s) == WILL_OK);
    puts("PASS WCODE 400 verified mapped hits across four acquire APIs: zero clocks/IO; validation, remap and digest integrity preserved");
    return 0;
}
