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
static bool rd(void *c, unsigned a, void *b, size_t n) {
    (void)c;
    memcpy(b, flash + a, n);
    return true;
}
static bool wr(void *c, unsigned a, const void *b, size_t n) {
    (void)c;
    if (fail && !--fail)
        return false;
    for (unsigned i = 0; i < n; i++)
        assert(flash[a + i] == 255);
    memcpy(flash + a, b, n);
    return true;
}
static bool erase(void *c, unsigned a, size_t n) {
    (void)c;
    assert(!(a % 4096 || n % 4096));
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
    will_code_backend_t io = {NULL, rd, wr, erase, rx, off, 2};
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
    puts("PASS native fetch, offline restart, 10 simulated write failures, corruption, pin, "
         "CLOCK, eviction");
}
