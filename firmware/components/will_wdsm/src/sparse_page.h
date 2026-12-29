#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

enum { SPARSE_PAGE = 4096, SPARSE_BLOCK = 64, SPARSE_MASK = 8 };

/* Zero blocks are reconstructed independently of any prior replica. */
static inline unsigned sparse_plan(const uint8_t *page, uint8_t mask[SPARSE_MASK]) {
    static const uint8_t zero[SPARSE_BLOCK];
    unsigned bytes = SPARSE_MASK;
    memset(mask, 0, SPARSE_MASK);
    for (unsigned i = 0; i < SPARSE_PAGE / SPARSE_BLOCK; ++i) {
        if (memcmp(page + i * SPARSE_BLOCK, zero, SPARSE_BLOCK)) {
            mask[i / 8] |= 1u << (i % 8);
            bytes += SPARSE_BLOCK;
        }
    }
    return bytes;
}

static inline bool sparse_valid(const uint8_t *wire, unsigned size) {
    if (size < SPARSE_MASK || size >= SPARSE_PAGE)
        return false;
    unsigned expected = SPARSE_MASK;
    for (unsigned i = 0; i < SPARSE_MASK; ++i)
        expected += __builtin_popcount(wire[i]) * SPARSE_BLOCK;
    return expected == size;
}

static inline void sparse_pack(uint8_t *wire, const uint8_t *page, const uint8_t *mask) {
    memcpy(wire, mask, SPARSE_MASK);
    wire += SPARSE_MASK;
    for (unsigned i = 0; i < SPARSE_PAGE / SPARSE_BLOCK; ++i) {
        if (mask[i / 8] & (1u << (i % 8))) {
            memcpy(wire, page + i * SPARSE_BLOCK, SPARSE_BLOCK);
            wire += SPARSE_BLOCK;
        }
    }
}

/* Check shape before touching staging. Duplicates must never modify it. */
static inline bool sparse_unpack(uint8_t *page, const uint8_t *wire, unsigned size, bool duplicate) {
    static const uint8_t zero[SPARSE_BLOCK];
    if (!sparse_valid(wire, size))
        return false;
    const uint8_t *next = wire + SPARSE_MASK;
    for (unsigned i = 0; i < SPARSE_PAGE / SPARSE_BLOCK; ++i) {
        bool present = wire[i / 8] & (1u << (i % 8));
        const uint8_t *data = present ? next : zero;
        if (duplicate) {
            if (memcmp(page, data, SPARSE_BLOCK))
                return false;
        } else {
            memcpy(page, data, SPARSE_BLOCK);
        }
        next += present ? SPARSE_BLOCK : 0;
        page += SPARSE_BLOCK;
    }
    return true;
}
