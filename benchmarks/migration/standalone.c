#include "sparse_page.h"
#include <assert.h>
#include <stdio.h>

static uint32_t rng = 0x12345678u;
static uint32_t random_word(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static unsigned fragments(unsigned payload) {
    unsigned total = payload + 20;
    return total <= 1442 ? 1 : (total + 1437) / 1438;
}
static void check(unsigned blocks) {
    uint8_t page[SPARSE_PAGE] = {0}, mask[SPARSE_MASK], wire[SPARSE_PAGE + SPARSE_MASK];
    uint8_t out[SPARSE_PAGE], saved[SPARSE_PAGE];
    for (unsigned i = 0; i < blocks; ++i) {
        unsigned block = (i * 37) % 64;
        for (unsigned j = 0; j < SPARSE_BLOCK; ++j)
            page[block * SPARSE_BLOCK + j] = (uint8_t)(1 + random_word() % 255);
    }
    unsigned size = sparse_plan(page, mask);
    assert(size == SPARSE_MASK + blocks * SPARSE_BLOCK);
    sparse_pack(wire, page, mask);
    if (size >= SPARSE_PAGE) {
        assert(!sparse_valid(wire, size));
        memcpy(out, page, SPARSE_PAGE); /* dense fallback */
        assert(memcmp(out, page, SPARSE_PAGE) == 0);
        return;
    }
    assert(sparse_valid(wire, size));
    memset(out, 0xa5, sizeof out);
    assert(sparse_unpack(out, wire, size, false));
    assert(memcmp(out, page, sizeof out) == 0);
    assert(sparse_unpack(out, wire, size, true));
    memcpy(saved, out, sizeof out);
    for (unsigned n = 0; n < size; ++n) {
        assert(!sparse_unpack(out, wire, n, false));
        assert(memcmp(out, saved, sizeof out) == 0);
    }
    if (blocks) {
        wire[SPARSE_MASK] ^= 1;
        assert(!sparse_unpack(out, wire, size, true));
        assert(memcmp(out, saved, sizeof out) == 0);
        wire[SPARSE_MASK] ^= 1;
    } else {
        out[SPARSE_PAGE - 1] = 1;
        memcpy(saved, out, sizeof out);
        assert(!sparse_unpack(out, wire, size, true));
        assert(memcmp(out, saved, sizeof out) == 0);
    }
}
int main(void) {
    const unsigned cases[] = {0, 16, 32, 64};
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        unsigned sparse = SPARSE_MASK + cases[i] * SPARSE_BLOCK;
        unsigned sent = sparse < SPARSE_PAGE ? sparse : SPARSE_PAGE;
        printf("blocks=%u sparse=%u sent=%u fragments=%u%s\n", cases[i], sparse, sent,
               fragments(sent), sparse >= SPARSE_PAGE ? " dense fallback" : "");
        check(cases[i]);
    }
    for (unsigned i = 0; i < 2000; ++i) check(random_word() % 65);
    puts("sparse roundtrip, fallback, truncation, duplicates and random cases passed");
    return 0;
}
