#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Fixed software backing locations; four service-local segment translations.
 * A segment is not a hardware protection mapping. Never expose its base to
 * applications. Validate the individual logical page before borrowing a view. */
enum { WILL_POOL_PAGES = 256, WILL_POOL_PAGE_BYTES = 4096,
       WILL_POOL_SEGMENT_PAGES = 16, WILL_POOL_GROUPS = 16,
       WILL_POOL_RESIDENT_SEGMENTS = 4, WILL_POOL_NO_GROUP = 255 };
typedef struct {
    uint32_t words[WILL_POOL_PAGES / 32];
} will_pool_bitmap_t;
typedef struct {
    uint8_t *groups[WILL_POOL_GROUPS];
    /* MRU order. Entries name fixed groups, not persistent page owners. */
    uint8_t resident[WILL_POOL_RESIDENT_SEGMENTS];
    will_pool_bitmap_t allocated, valid, mapped, dirty;
    uint64_t hits, misses, replacements;
} will_page_pool_t;
bool will_page_pool_open(will_page_pool_t *);
void will_page_pool_close(will_page_pool_t *);
uint8_t *will_page_pool_reserve(will_page_pool_t *, unsigned page);
void will_page_pool_release(will_page_pool_t *, unsigned page, uint8_t *expected);
void will_page_pool_publish(will_page_pool_t *, unsigned page);
void will_page_pool_freeze(will_page_pool_t *, unsigned page);
uint8_t *will_page_pool_access(will_page_pool_t *, unsigned page,
                                    unsigned pinned_page);
void will_page_pool_dirty(will_page_pool_t *, unsigned page);
bool will_page_pool_test(const will_pool_bitmap_t *, unsigned page);
unsigned will_page_pool_count(const will_pool_bitmap_t *);
