#ifndef WILLOS_COMMON_TYPES_H
#define WILLOS_COMMON_TYPES_H

#include <stdbool.h>
#include <stdint.h>

/* Node zero is unassigned. Epoch zero denotes an unknown session.
 * Request IDs are scoped to their issuing node, epoch and service. */
typedef uint8_t will_node_id_t;
/* The 9-member build has a separate on-wire VIEW and storage layout. The
 * default 8-member build retains byte masks, ABI and existing stores. */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_WILL_CLUSTER_NINE) && CONFIG_WILL_CLUSTER_NINE
#define WILL_NODE_CAPACITY 9
#define WILL_NODE_MASK_BYTES 2
typedef uint16_t will_node_mask_t;
#else
#define WILL_NODE_CAPACITY 8
#define WILL_NODE_MASK_BYTES 1
typedef uint8_t will_node_mask_t;
#endif
typedef uint32_t will_request_id_t;
typedef uint64_t will_epoch_t;
typedef uint32_t will_version_t;
typedef uint64_t will_gaddr_t;
typedef uint32_t will_page_id_t;
typedef uint32_t will_capabilities_t;
enum { WILL_PAGE_BITMAP_PAGES = 256, WILL_PAGE_BITMAP_WORDS = 8 };
typedef struct { uint32_t words[WILL_PAGE_BITMAP_WORDS]; } will_page_bitmap_t;
static inline bool will_page_bitmap_test(const will_page_bitmap_t *map,
                                         will_page_id_t page) {
    return page < WILL_PAGE_BITMAP_PAGES &&
           (map->words[page / 32] & (UINT32_C(1) << (page % 32)));
}
static inline void will_page_bitmap_set(will_page_bitmap_t *map,
                                        will_page_id_t page) {
    if (page < WILL_PAGE_BITMAP_PAGES)
        map->words[page / 32] |= UINT32_C(1) << (page % 32);
}
static inline void will_page_bitmap_clear(will_page_bitmap_t *map,
                                          will_page_id_t page) {
    if (page < WILL_PAGE_BITMAP_PAGES)
        map->words[page / 32] &= ~(UINT32_C(1) << (page % 32));
}

typedef struct {
    uint32_t offset, length;
} will_range_t;

/* A range represents a nonempty half-open interval within a byte extent. */
static inline bool will_range_valid(will_range_t range, uint32_t extent) {
    return range.length && range.offset <= extent &&
           range.length <= extent - range.offset;
}

#endif
