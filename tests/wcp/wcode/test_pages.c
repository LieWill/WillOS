#define _GNU_SOURCE
#include "willos/wcode/pages.h"
#include <assert.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
enum { P = WILL_CODE_SIZE, B = WILL_CODE_BASE };
static unsigned char flash[16 * P], image[P];
static int fail, calls;
static bool fail_after_crc;
static size_t max_data_write, write_boundary;
static bool fail_erase, async_active, async_corrupt, assert_overlap;
static unsigned begins, finishes, overlap_writes, overlap_erases;
static unsigned reject_begin, reject_finish, async_offset, async_length;
static uint8_t *async_dest;
static const will_code_pull_plan_t *expected_plan;
static unsigned expected_offset;
static void check_plan(unsigned bytes, unsigned k, unsigned n) {
    if (!expected_plan) return;
    assert(k == expected_offset);
    assert(n == will_wcode_plan_length(expected_plan, bytes, k));
    expected_offset += n;
}
static will_status_t async_begin(void *c, const will_code_page_t *p,
                                 unsigned k, void *b, unsigned n) {
    (void)c;
    assert(!async_active && n && n <= 8192 && k + n <= p->unit.byte_size);
    check_plan(p->unit.byte_size, k, n);
    if (++begins == reject_begin) return WILL_ERR_REJECTED;
    async_active = true;
    async_offset = k;
    async_dest = b;
    async_length = n;
    return WILL_OK;
}
static will_status_t async_finish(void *c) {
    (void)c;
    assert(async_active);
    async_active = false;
    ++finishes;
    if (finishes == reject_finish) return WILL_ERR_TIMEOUT;
    memcpy(async_dest, image + async_offset, async_length);
    if (async_corrupt) async_dest[0] ^= 1;
    return WILL_OK;
}
static const will_code_pull_async_t asynchronous = {async_begin, async_finish};
static void reset_async(void) {
    assert(!async_active);
    begins = finishes = overlap_writes = overlap_erases = 0;
    reject_begin = reject_finish = 0;
    fail_erase = async_corrupt = false;
}
static bool rd(void *c, unsigned a, void *b, size_t n) {
    (void)c;
    memcpy(b, flash + a, n);
    return true;
}
static bool wr(void *c, unsigned a, const void *b, size_t n) {
    (void)c;
    if (async_active) {
        assert(a >= P && b != async_dest);
        ++overlap_writes;
    }
    if (assert_overlap && a >= P && a % P == 0) assert(async_active);
    if (fail && !--fail)
        return false;
    for (unsigned i = 0; i < n; i++)
        assert(flash[a + i] == 255);
    memcpy(flash + a, b, n);
    if (a >= P) {
        if (n > max_data_write) max_data_write = n;
        if (write_boundary) assert(n <= write_boundary - a % write_boundary);
    }
    if (fail_after_crc && a < P && n == 4) {
        fail_after_crc = false;
        return false; /* Persisted despite error: outcome unknown. */
    }
    return true;
}
static bool erase(void *c, unsigned a, size_t n) {
    (void)c;
    assert(!(a % 4096 || n % 4096));
    if (async_active) {
        assert(a >= P);
        ++overlap_erases;
    }
    if (fail_erase && a >= P) return false;
    memset(flash + a, 255, n);
    return true;
}
static bool rx(void *c, unsigned a, uintptr_t v) {
    (void)c;
    void *p = (void *)v;
    assert(!mprotect(p, P, PROT_READ | PROT_WRITE));
    memcpy(p, flash + a, P);
    return !mprotect(p, P, PROT_READ | PROT_EXEC);
}
static bool off(void *c, uintptr_t v) {
    (void)c;
    return !mprotect((void *)v, P, PROT_NONE);
}
static will_status_t pull(void *c, const will_code_page_t *p, unsigned k,
                          void *b, unsigned n) {
    if (c) {
        assert(p->unit.id == 2 && k == 0);
        ++*(unsigned *)c;
        return WILL_ERR_OFFLINE;
    }
    assert(n && n <= 8192 && k + n <= p->unit.byte_size);
    check_plan(p->unit.byte_size, k, n);
    calls++;
    memcpy(b, image + k, n);
    return WILL_OK;
}
static will_code_space_t *s;
static int request[2], reply[2];
static void fault(int sig, siginfo_t *i, void *ctx) {
    uintptr_t pc = (uintptr_t)i->si_addr;
    if (sig != SIGSEGV || pc != B ||
        ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP] != B ||
        write(request[1], &pc, sizeof pc) != sizeof pc ||
        read(reply[0], &pc, sizeof pc) != sizeof pc)
        _exit(77);
}
static void *loader(void *ctx) {
    uintptr_t pc;
    assert(read(request[0], &pc, sizeof pc) == sizeof pc);
    assert(!will_wcode_acquire_page(s, pc, ctx ? NULL : pull, NULL, 4096));
    assert(write(reply[1], &pc, sizeof pc) == sizeof pc);
    return NULL;
}
static void run(void *offline) {
    pthread_t t;
    assert(!pthread_create(&t, NULL, loader, offline));
    int (*volatile fn)(void) = (void *)(uintptr_t)B;
    assert(fn() == 42);
    assert(!pthread_join(t, NULL));
    assert(!will_wcode_release_page(s, B));
}
int main(void) {
    memset(flash, 255, sizeof flash);
    memcpy(image, "\xb8\x2a\0\0\0\xc3", 6);
    will_code_page_t pages[20] = {0};
    for (unsigned i = 0; i < 20; i++) {
        pages[i].unit = (will_code_unit_t){.id = i + 1,
                                           .provider = 1,
                                           .abi = 1,
                                           .version = 1,
                                           .logical_address = B + i * P,
                                           .byte_size = 6};
        SHA256(image, P, pages[i].unit.sha256);
    }
    will_code_manifest_t m = {.pages = pages, .count = 20};
    will_code_backend_t io = {NULL, rd, wr, erase, rx, off, 2, NULL, NULL};
    assert(mmap((void *)B, P * 20, PROT_NONE,
                MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1,
                0) == (void *)B);
    struct sigaction sa = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO}, old;
    assert(!pipe(request) && !pipe(reply) && !sigaction(SIGSEGV, &sa, &old));
    s = will_wcode_open(&m, io);
    assert(s);
    run(NULL);
    assert(calls == 1 && will_wcode_stats(s).writes == 8);
    assert(!will_wcode_close(s));
    s = will_wcode_open(&m, io);
    run(s);
    assert(calls == 1 && will_wcode_stats(s).flash_hits == 1);
    assert(!sigaction(SIGSEGV, &old, NULL));
    for (int step = 1; step <= 10; step++) {
        fail = step;
        assert(will_wcode_acquire_page(s, B + P, pull, NULL, 4096) ==
               WILL_ERR_IO);
        assert(!will_wcode_close(s));
        s = will_wcode_open(&m, io);
        assert(!will_wcode_acquire_page(s, B, NULL, NULL, 4096));
        assert(!will_wcode_release_page(s, B));
        assert(will_wcode_acquire_page(s, B + P, NULL, NULL, 4096) ==
               WILL_ERR_OFFLINE);
    }
    /* With a stale second page, fail offline before any physical mutation. */
    assert(!will_wcode_acquire_page(s, B + P, pull, NULL, 4096));
    assert(!will_wcode_release_page(s, B + P));
    assert(!will_wcode_close(s));
    static unsigned char before[sizeof flash];
    memcpy(before, flash, sizeof flash);
    pages[1].layout[0] ^= 1;
    s = will_wcode_open(&m, io);
    unsigned misses = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        assert(!will_wcode_acquire_page(s, B, pull, &misses, 4096));
        assert(will_wcode_acquire_page(s, B + P, pull, &misses, 4096) ==
               WILL_ERR_OFFLINE);
        assert(!will_wcode_release_page(s, B));
    }
    assert(misses == 2 && !memcmp(before, flash, sizeof flash));
    assert(!will_wcode_close(s));
    pages[1].layout[0] ^= 1;
    s = will_wcode_open(&m, io);
    assert(!will_wcode_acquire_page(s, B + P, NULL, NULL, 4096));
    assert(!will_wcode_release_page(s, B + P));
    puts("PASS offline second page twice, flash unchanged, original reusable");
    flash[P] ^= 1;
    assert(!will_wcode_close(s));
    s = will_wcode_open(&m, io);
    assert(will_wcode_acquire_page(s, B, NULL, NULL, 4096) == WILL_ERR_OFFLINE);
    assert(!will_wcode_acquire_page(s, B, pull, NULL, 4096));
    assert(will_wcode_evict_page(s, 1) == WILL_ERR_BUSY);
    for (int i = 1; i < 20; i++) {
        assert(!will_wcode_acquire_page(s, B + i * P, pull, NULL, 4096));
        assert(!will_wcode_release_page(s, B + i * P));
    }
    assert(will_wcode_stats(s).evictions == 6);
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    /* Compare two independent cache histories. No pinned pages during the scan. */
    for (int warm = 0; warm <= 1; ++warm) {
        memset(flash, 255, sizeof flash);
        s = will_wcode_open(&m, io);
        assert(s);
        for (int i = 0; i <= 19 + warm; ++i) {
            uintptr_t pc = B + (i > warm ? i - warm : 0) * P;
            assert(!will_wcode_acquire_page(s, pc, pull, NULL, 4096));
            assert(!will_wcode_release_page(s, pc));
        }
        will_code_stats_t stats = will_wcode_stats(s);
        assert(stats.erases == 20 && stats.evictions == 6);
        assert(!will_wcode_close(s));
        s = will_wcode_open(&m, io);
        assert(s);
        will_status_t result = will_wcode_acquire_page(s, B, NULL, NULL, 4096);
        assert(result == (warm ? WILL_OK : WILL_ERR_OFFLINE));
        if (warm) assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_stats(s).erases);
        assert(!will_wcode_close(s));
        printf("scan,first_page_visits=%d,slot_erases=%llu,evictions=%llu,retained=%d\n",
               warm + 1, (unsigned long long)stats.erases,
               (unsigned long long)stats.evictions, result == WILL_OK);
    }
    /* Keep ten hot pages, then promote one more. A repeated already-hot
     * hit must still refresh age, so page 1 (not page 0) is demoted.
     * The subsequently installed cold pages are younger; the cap can
     * be observed by which page is evicted when the cache fills. */
    memset(flash,255,sizeof flash);
    s=will_wcode_open(&m,io); assert(s);
    for(unsigned i=0;i<10;i++)
        for(unsigned visit=0;visit<2;visit++) {
            assert(will_wcode_acquire_page(s,B+i*P,pull,NULL,4096)==WILL_OK);
            assert(will_wcode_release_page(s,B+i*P)==WILL_OK);
        }
    for(unsigned j=0;j<20;j++) {
        assert(will_wcode_acquire_page(s,B,NULL,NULL,4096)==WILL_OK);
        assert(will_wcode_release_page(s,B)==WILL_OK);
    }
    for(unsigned i=10;i<15;i++)
        for(unsigned visit=0;visit<(i==10?2u:1u);visit++) {
            assert(will_wcode_acquire_page(s,B+i*P,pull,NULL,4096)==WILL_OK);
            assert(will_wcode_release_page(s,B+i*P)==WILL_OK);
        }
    assert(will_wcode_stats(s).evictions==1);
    assert(will_wcode_acquire_page(s,B+P,NULL,NULL,4096)==WILL_ERR_OFFLINE);
    for(unsigned i=0;i<15;i++) if(i!=1) {
        assert(will_wcode_acquire_page(s,B+i*P,NULL,NULL,4096)==WILL_OK);
        assert(will_wcode_release_page(s,B+i*P)==WILL_OK);
    }
    assert(will_wcode_close(s)==WILL_OK);
    puts("PASS ten hot pages, repeated hit refreshes age, promotion demotes oldest and evicts it before younger cold pages");
    /* A warm direct call bypasses the exception handler. Protect every
     * mapped return address until the execution scope has ended. */
    memset(flash, 255, sizeof flash);
    io.mappings = WILL_CODE_SLOTS - 1;
    s = will_wcode_open(&m, io);
    uintptr_t pinned[WILL_CODE_SLOTS - 1];
    for (unsigned i = 0; i < io.mappings; ++i) {
        assert(!will_wcode_acquire_page(s, B + i * P, pull, NULL, 4096));
        assert(!will_wcode_release_page(s, B + i * P));
    }
    unsigned pins = will_wcode_pin_mapped(s, pinned, io.mappings);
    assert(pins == 14);
    assert(will_wcode_acquire_page(s, B + 14 * P, pull, NULL, 4096) ==
           WILL_ERR_NO_SPACE);
    assert(!will_wcode_unmap_idle(s) && !will_wcode_stats(s).unmaps);
    while (pins)
        assert(!will_wcode_release_page(s, pinned[--pins]));
    assert(!will_wcode_acquire_page(s, B + 14 * P, pull, NULL, 4096));
    assert(will_wcode_stats(s).evictions == 1);
    assert(!will_wcode_release_page(s, B + 14 * P));
    will_wcode_prefer(s, 0x3fff);
    for(unsigned i=0;i<14;i++){
        assert(!will_wcode_acquire_page(s,B+i*P,pull,NULL,4096));
        assert(!will_wcode_release_page(s,B+i*P));
    }
    assert(will_wcode_stats(s).evictions == 2);
    assert(!will_wcode_close(s));
    puts("PASS warm scope pins 14 pages, refuses overflow, evicts after release");
    /* The transport cap need not divide the 8 KiB flash buffer. */
    memset(flash, 255, sizeof flash);
    pages[0].unit.byte_size = 17017;
    for (unsigned i = 0; i < pages[0].unit.byte_size; i++)
        image[i] = (unsigned char)(i * 37u);
    SHA256(image, P, pages[0].unit.sha256);
    calls = 0;
    s = will_wcode_open(&m, io);
    assert(s && !will_wcode_acquire_page(s, B, pull, NULL, 3000));
    assert(calls == 6);
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    /* A full page uses nine requests at the 8184-byte wire limit. */
    memset(flash, 255, sizeof flash);
    pages[0].unit.byte_size = P;
    for (unsigned i = 0; i < P; i++) image[i] = (unsigned char)(i * 37u);
    SHA256(image, P, pages[0].unit.sha256);
    calls = 0;
    s = will_wcode_open(&m, io);
    assert(s && !will_wcode_acquire_page(s, B, pull, NULL, 8184));
    assert(calls == 9 && will_wcode_stats(s).bytes == P);
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    /* Small transport batches must still coalesce flash writes. */
    memset(flash, 255, sizeof flash);
    calls = 0;
    s = will_wcode_open(&m, io);
    assert(s && !will_wcode_acquire_page(s, B, pull, NULL, 31));
    assert(calls == (P + 30) / 31);
    assert(will_wcode_stats(s).writes <= 9);
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    /* Async cold installs pipeline the next radio request with Flash.
     * Data arrives at finish, so writing an unfinished buffer fails SHA. */
    const unsigned sizes[] = {P, 17017};
    for (unsigned k = 0; k < 2; k++) {
        reset_async();
        memset(flash, 255, sizeof flash);
        memset(image, 0, P);
        pages[0].unit.byte_size = sizes[k];
        for (unsigned i = 0; i < sizes[k]; i++) image[i] = (uint8_t)(i * 37u);
        SHA256(image, P, pages[0].unit.sha256);
        const unsigned expected = (sizes[k] + 8183) / 8184;
        assert_overlap = true;
        s = will_wcode_open(&m, io);
        assert(s && !will_wcode_acquire_page_async(s, B, pull, NULL, 8184, &asynchronous));
        assert(!async_active && begins == expected && finishes == expected);
        assert(!overlap_erases && overlap_writes == expected - 1);
        will_code_stats_t stats = will_wcode_stats(s);
        assert(stats.pipeline_pages == 1 && !stats.pipeline_fallbacks && stats.bytes == sizes[k]);
        assert(stats.pull_us >= stats.pull_wait_us &&
               stats.pull_us - stats.pull_wait_us == stats.pipeline_window_us);
        assert(!memcmp((void *)(uintptr_t)B, image, P));
        assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_close(s));
        assert_overlap = false;
        /* A warm restart still verifies the full padded page and needs no transport. */
        s = will_wcode_open(&m, io);
        assert(s && !will_wcode_acquire_page_async(s, B, NULL, NULL, 8184, &asynchronous));
        assert(begins == expected && !will_wcode_stats(s).pipeline_pages);
        assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_close(s));
    }
    /* An offline initial pull does not mutate Flash. The erase happens
     * before the next begin; a write failure drains any accepted request. */
    for (unsigned mode = 0; mode < 6; mode++) {
        reset_async();
        memset(flash, 255, sizeof flash);
        if (mode == 0) reject_finish = 1;
        if (mode == 1) reject_begin = 2;
        if (mode == 2) fail_erase = true;
        if (mode == 3) fail = 1;
        if (mode == 4) reject_finish = 2;
        if (mode == 5) async_corrupt = true;
        s = will_wcode_open(&m, io);
        const will_status_t expected[] = {WILL_ERR_TIMEOUT, WILL_ERR_REJECTED,
            WILL_ERR_IO, WILL_ERR_IO, WILL_ERR_TIMEOUT, WILL_ERR_REJECTED};
        assert(will_wcode_acquire_page_async(s, B, pull, NULL, 8184, &asynchronous) == expected[mode]);
        assert(!async_active && !will_wcode_stats(s).pipeline_pages);
        assert(finishes == begins - (mode == 1));
        if (mode == 0 || mode == 2) assert(!will_wcode_stats(s).erases);
        if (mode == 5) assert(will_wcode_stats(s).corrupt == 1);
        assert(!will_wcode_close(s));
        s = will_wcode_open(&m, io);
        assert(will_wcode_acquire_page(s, B, NULL, NULL, 8184) == WILL_ERR_OFFLINE);
        assert(!will_wcode_close(s));
    }
    /* Unaligned transport caps must fall back to the coalescing sync path. */
    reset_async();
    memset(flash, 255, sizeof flash);
    s = will_wcode_open(&m, io);
    assert(s && !will_wcode_acquire_page_async(s, B, pull, NULL, 31, &asynchronous));
    assert(!begins && !finishes && will_wcode_stats(s).pipeline_fallbacks == 1);
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    puts("PASS async ordering, failure drain, corruption, tail and sync fallback");
    /* Write choices are independent and opt-in. Test bounded actual backend
     * calls, exact byte accounting including zero padding and reopen SHA. */
    for (unsigned mode = 0; mode < 3; mode++) {
        memset(flash, 255, sizeof flash);
        max_data_write = 0;
        s = will_wcode_open(&m, io);
        const will_code_write_options_t opt = {
            .write_quantum = mode == 1 ? 4096 : 0,
            .bounce_bytes = mode == 2 ? 1024 : 0,
        };
        assert(will_wcode_configure_io(s, &(will_code_write_options_t){.bounce_bytes = 2048}) == WILL_ERR_INVALID);
        assert(will_wcode_configure_io(s, &(will_code_write_options_t){.write_quantum = 31}) == WILL_ERR_INVALID);
        assert(!will_wcode_configure_io(s, &opt));
        write_boundary = opt.write_quantum;
        assert(!will_wcode_acquire_page(s, B, pull, NULL, 8184));
        write_boundary = 0;
        will_code_stats_t stats = will_wcode_stats(s);
        assert(stats.program_bytes == P && stats.program_unknown_bytes == P &&
               stats.program_calls == stats.writes && stats.program_us == stats.write_us);
        assert(max_data_write <= (mode == 1 ? 4096u : mode == 2 ? 1024u : 8192u));
        assert(stats.bounce_bytes == (mode == 2 ? P : 0));
        assert(!memcmp((void *)(uintptr_t)B, image, P));
        assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_close(s));
        s = will_wcode_open(&m, io);
        assert(!will_wcode_acquire_page(s, B, NULL, NULL, 8184));
        assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_close(s));
    }
    const will_code_write_options_t pre = {.preerase = true};
    memset(flash, 255, sizeof flash);
    s = will_wcode_open(&m, io);
    assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_BUSY);
    assert(!will_wcode_configure_io(s, &pre));
    assert(will_wcode_preerase_step(s, true, false, false) == WILL_ERR_BUSY);
    assert(will_wcode_preerase_step(s, true, true, true) == WILL_ERR_BUSY);
    assert(!will_wcode_stats(s).preerase_units);
    for (unsigned i = 0; i < 16; i++) assert(!will_wcode_preerase_step(s, true, true, false));
    assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_BUSY);
    assert(will_wcode_stats(s).preerase_prepared == 1 && will_wcode_stats(s).preerase_units == 16);
    reset_async();
    reject_finish = 1;
    assert(will_wcode_acquire_page_async(s, B, pull, NULL, 8184, &asynchronous) == WILL_ERR_TIMEOUT);
    assert(!will_wcode_stats(s).preerase_used && !will_wcode_stats(s).erases);
    reset_async();
    assert(!will_wcode_acquire_page_async(s, B, pull, NULL, 8184, &asynchronous));
    assert(will_wcode_stats(s).preerase_used == 1 && !will_wcode_stats(s).erases);
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));

    /* Open-time filtering of a stale manifest must not free the slot
     * referenced by the durable index. Background chooses a different slot. */
    memcpy(before, flash, sizeof flash);
    pages[0].layout[0] ^= 1;
    s = will_wcode_open(&m, io);
    assert(!will_wcode_configure_io(s, &pre));
    assert(!will_wcode_preerase_step(s, true, true, false));
    assert(!memcmp(flash + P, before + P, P));
    assert(will_wcode_preerase_step(s, false, true, false) == WILL_ERR_BUSY);
    assert(will_wcode_stats(s).preerase_discarded == 1);
    assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_BUSY);
    assert(!will_wcode_close(s));
    pages[0].layout[0] ^= 1;
    s = will_wcode_open(&m, io);
    assert(!will_wcode_acquire_page(s, B, NULL, NULL, 8184));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));

    /* Partial/failed background erase is never recognized as complete.
     * On reset even a fully erased token is lost, forcing fresh erase. */
    for (unsigned mode = 0; mode < 3; mode++) {
        memset(flash, 255, sizeof flash);
        reset_async();
        s = will_wcode_open(&m, io);
        assert(!will_wcode_configure_io(s, &pre));
        for (unsigned j = 0; j < (mode == 2 ? 16u : 3u); j++)
            assert(!will_wcode_preerase_step(s, true, true, false));
        if (mode == 1) {
            fail_erase = true;
            assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_IO);
            assert(will_wcode_stats(s).preerase_failed == 1);
            fail_erase = false;
            assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_BUSY);
        }
        if (mode == 2) {
            assert(!will_wcode_close(s));
            s = will_wcode_open(&m, io);
            assert(!will_wcode_configure_io(s, &pre));
        }
        assert(!will_wcode_acquire_page(s, B, pull, NULL, 8184));
        assert(will_wcode_stats(s).erases == 1 && !will_wcode_stats(s).preerase_used);
        assert(!will_wcode_release_page(s, B));
        assert(!will_wcode_close(s));
    }
    /* CRC-last write can be durable despite its reported failure. Fence
     * subsequent mutations and recover from the accepted index on reopen. */
    memset(flash, 255, sizeof flash);
    s = will_wcode_open(&m, io);
    assert(!will_wcode_configure_io(s, &pre));
    fail_after_crc = true;
    assert(will_wcode_acquire_page(s, B, pull, NULL, 8184) == WILL_ERR_IO);
    memcpy(before, flash, sizeof flash);
    assert(will_wcode_preerase_step(s, true, true, false) == WILL_ERR_BUSY);
    assert(will_wcode_acquire_page(s, B + P, pull, NULL, 8184) == WILL_ERR_IO);
    assert(!memcmp(before, flash, sizeof flash));
    assert(!will_wcode_close(s));
    s = will_wcode_open(&m, io);
    assert(!will_wcode_acquire_page(s, B, NULL, NULL, 8184));
    assert(!memcmp((void *)(uintptr_t)B, image, P));
    assert(!will_wcode_release_page(s, B));
    assert(!will_wcode_close(s));
    puts("PASS write quantum, small bounce, durable preerase, partial/failure/reset, CRC fence");
    /* Negotiated geometry, including short pages and narrow peers. */
    const will_code_pull_plan_t fixed = will_wcode_plan_page(P, 8184, 1442, 1438, 1, false);
    const will_code_pull_plan_t aligned = will_wcode_plan_page(P, 8184, 1442, 1438, 1, true);
    assert(fixed.batch == 8184 && !fixed.requests && !fixed.tail);
    assert(aligned.batch == 7188 && aligned.tail == 8032 && aligned.requests == 9);
    const unsigned geometry[][5] = {
        {P,8184,194,194,5}, {P,8184,1442,1438,5},
        {P-1,8184,1442,1438,1}, {P,4096,1442,1438,1}
    };
    for (unsigned i = 0; i < sizeof geometry / sizeof geometry[0]; ++i) {
        const unsigned *g = geometry[i];
        will_code_pull_plan_t plan = will_wcode_plan_page(g[0],g[1],g[2],g[3],g[4],true);
        unsigned requests = 0;
        for (unsigned pos = 0; pos < g[0]; ++requests) {
            unsigned n = will_wcode_plan_length(&plan, g[0], pos);
            assert(n && n <= g[1] && n <= g[0]-pos);
            assert(pos + n == g[0] || !(n & 3u));
            pos += n;
        }
        assert(requests == (g[0] + g[1] - 1) / g[1]);
    }
    assert(!will_wcode_plan_page(P,8184,0,0,0,true).requests);
    assert(!will_wcode_plan_length(&aligned, P, 1));
    assert(!will_wcode_plan_length(&aligned, P-1, 0));
    assert(!will_wcode_plan_length(&aligned, P, P));
    pages[0].unit.byte_size = P;
    for (unsigned i=0; i<P; ++i) image[i] = (uint8_t)(i*37u);
    SHA256(image, P, pages[0].unit.sha256);
    for (unsigned mode=0; mode<2; ++mode) {
        const will_code_pull_plan_t *plan = mode ? &aligned : &fixed;
        unsigned requests=0, fragments=0;
        for (unsigned offset=0; offset<P;) {
            unsigned n = will_wcode_plan_length(plan, P, offset);
            assert(n && !(n & 3u) && n<=8184 && offset+n<=P);
            fragments += n+1<=1442 ? 1 : (n+1+1437)/1438;
            offset += n;
            requests++;
        }
        assert(requests==9 && fragments==(mode ? 46u : 49u));
        for (unsigned pipeline=0; pipeline<2; ++pipeline) {
            memset(flash, 255, sizeof flash);
            reset_async();
            calls=0;
            expected_plan=plan;
            expected_offset=0;
            s=will_wcode_open(&m, io);
            const will_code_pull_plan_t malformed = {7188, 8031, 9};
            assert(will_wcode_acquire_page_planned(s, B, pull, NULL, &malformed, NULL) == WILL_ERR_INVALID);
            assert(!will_wcode_acquire_page_planned(s, B, pull, NULL, plan,
                pipeline ? &asynchronous : NULL));
            assert(expected_offset==P && (pipeline ? begins==9 && finishes==9 : calls==9));
            assert(will_wcode_stats(s).bytes==P && will_wcode_stats(s).program_bytes==P);
            assert(!memcmp((void *)(uintptr_t)B, image, P));
            assert(!will_wcode_release_page(s, B));
            assert(!will_wcode_close(s));
            expected_plan=NULL;
        }
    }
    /* An accepted next receive is still drained on Flash failure. */
    reset_async();
    memset(flash, 255, sizeof flash);
    fail=1;
    s=will_wcode_open(&m, io);
    assert(will_wcode_acquire_page_planned(s, B, pull, NULL, &aligned, &asynchronous)==WILL_ERR_IO);
    assert(begins==2 && finishes==2 && !async_active);
    assert(!will_wcode_close(s));
    s=will_wcode_open(&m, io);
    assert(will_wcode_acquire_page_planned(s, B, NULL, NULL, &aligned, NULL)==WILL_ERR_OFFLINE);
    assert(!will_wcode_close(s));
    puts("PASS 64KiB aligned planner: 9 RPC/46 response fragments, fixed 9/49; serial and pipeline parity");
    puts("PASS native fetch, offline restart, 10 simulated write failures, corruption, pin, "
         "CLOCK, eviction");
}
