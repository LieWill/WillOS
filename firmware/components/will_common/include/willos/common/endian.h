#ifndef WILLOS_COMMON_ENDIAN_H
#define WILLOS_COMMON_ENDIAN_H

#include <stdint.h>

/* Callers supply at least width bytes. A null pointer or width above eight
 * yields zero on read and leaves memory untouched on write. */
static inline uint64_t will_read_le(const uint8_t *bytes, unsigned width) {
    if (!bytes || width > sizeof(uint64_t))
        return 0;
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint64_t)bytes[i] << (i * 8);
    return value;
}

static inline void will_write_le(uint8_t *bytes, uint64_t value,
                                 unsigned width) {
    if (!bytes || width > sizeof(value))
        return;
    for (unsigned i = 0; i < width; ++i)
        bytes[i] = (uint8_t)(value >> (i * 8));
}

#endif
