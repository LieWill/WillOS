#pragma once
#include <stdint.h>
#include <stdbool.h>

/* Order-zero object allocation. Reconstruct the maximal free buddies from
 * the authoritative directory so aborts and remote commits cannot stale a list. */
typedef struct { unsigned first, count; } will_block_t;
static inline unsigned will_bits(unsigned first, unsigned count) {
    return ((1u << count) - 1) << first;
}
static inline will_block_t will_buddy(unsigned mask, unsigned page) {
    unsigned n = 1;
    while (n < 16) {
        unsigned pair = will_bits(page & ~(2*n-1), 2*n);
        if ((mask & pair) != pair) break;
        n *= 2;
    }
    return (will_block_t){page & ~(n-1), n};
}
static inline unsigned will_buddy_take(unsigned available, unsigned local) {
    unsigned best = 16, cost = ~0u;
    for (unsigned bits = available; bits; bits &= bits-1) {
        unsigned i = __builtin_ctz(bits);
        unsigned score = will_buddy(available,i).count * 32 -
                         will_buddy(local | (1u<<i),i).count;
        if (score < cost) { cost = score; best = i; }
    }
    return best;
}

typedef struct {
    unsigned eligible, allowed, pinned;
    uint64_t clock, touched[16];
    will_block_t slot[3];
    unsigned hits, misses, drops;
} will_regions_t;

/* Rebuild from eligible pages, never from a bounding interval. The
 * preferred page and pinned page outrank recency. Revocation can split
 * a large region into more than three blocks. Excess blocks stay resident. */
static inline void will_repack(will_regions_t *r, unsigned preferred) {
    unsigned left = r->eligible, old = r->allowed;
    r->allowed = 0;
    for (unsigned s = 0; s < 3; ++s) {
        r->slot[s] = (will_block_t){0};
        if (!left) continue;
        unsigned must = left & (preferred | r->pinned);
        unsigned i = __builtin_ctz(must ? must : left);
        if (!must) {
            for (unsigned b = left; b; b &= b-1) {
                unsigned j = __builtin_ctz(b);
                if (r->touched[j] > r->touched[i]) i = j;
            }
        }
        will_block_t block = will_buddy(left, i);
        r->slot[s] = block;
        unsigned mask = will_bits(block.first, block.count);
        r->allowed |= mask;
        left &= ~mask;
    }
    r->drops += __builtin_popcount(old & left);
}
static inline void will_region_set(will_regions_t *r, unsigned i, bool grant) {
    unsigned bit = 1u << i;
    if (grant) {
        r->touched[i] = ++r->clock;
        if (r->allowed & bit) { ++r->hits; return; }
        ++r->misses;
        r->eligible |= bit;
    } else {
        r->eligible &= ~bit;
    }
    will_repack(r, grant ? bit : 0);
}
