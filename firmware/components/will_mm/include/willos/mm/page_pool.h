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
#ifndef ESP_PLATFORM
    /* Linux simulation only: identical bytes through a service-private
     * alias and an independently protected application alias. */
    uint8_t *guarded_storage, *guarded_application;
#endif
    /* MRU order. Entries name fixed groups, not persistent page owners. */
    uint8_t resident[WILL_POOL_RESIDENT_SEGMENTS];
    will_pool_bitmap_t allocated, valid, mapped, dirty;
    /* Unpublished mode6 transfer stage whose old contents must not be read
     * or published until a successful full authenticated overwrite. */
    will_pool_bitmap_t needs_full;
    uint64_t hits, misses, replacements;
} will_page_pool_t;
bool will_page_pool_open(will_page_pool_t *);
/* Replace an empty pool with a guarded Linux backend. MCU implementation
 * is intentionally unsupported until the 16 KiB/4 KiB probe passes. */
bool will_page_pool_enable_guarded(will_page_pool_t *);
bool will_page_pool_guarded(const will_page_pool_t *);
void *will_page_pool_guard_address(const will_page_pool_t *, unsigned page);
bool will_page_pool_grant(will_page_pool_t *, unsigned page);
bool will_page_pool_revoke(will_page_pool_t *, unsigned page);
/* Owner-only, service-private copy of an already frozen page. */
/* Lab-only page0 is an application PMA slot; ordinary service pages remain
 * private and never receive a CPU application alias. Host/nonfixture false. */
bool will_page_pool_fixture(const will_page_pool_t *);
bool will_page_pool_fixture_page(const will_page_pool_t *,unsigned page);
bool will_page_pool_single_guarded(const will_page_pool_t *);
bool will_page_pool_single_page(const will_page_pool_t *,unsigned page);
bool will_page_pool_snapshot_into(will_page_pool_t *,unsigned page,void *private_buffer);
const uint8_t *will_page_pool_frozen_data(will_page_pool_t *, unsigned page);
/* Install incoming bytes only into an unpublished, reserved full page.
 * Does not publish or grant application permissions. */
bool will_page_pool_store_staged(will_page_pool_t *,unsigned page,
                                uint8_t *stage,const void *bytes,size_t count);
void will_page_pool_close(will_page_pool_t *);
uint8_t *will_page_pool_reserve(will_page_pool_t *, unsigned page);
/* P2P receiver only: reserve a denied unpublished full-overwrite stage.
 * Ordinary/legacy pools retain the zeroed reserve contract.
 * No pointer dereference or publish until store_staged succeeds. */
uint8_t *will_page_pool_reserve_full(will_page_pool_t *, unsigned page);
void will_page_pool_release(will_page_pool_t *, unsigned page, uint8_t *expected);
void will_page_pool_publish(will_page_pool_t *, unsigned page);
void will_page_pool_freeze(will_page_pool_t *, unsigned page);
uint8_t *will_page_pool_access(will_page_pool_t *, unsigned page,
                                    unsigned pinned_page);
void will_page_pool_dirty(will_page_pool_t *, unsigned page);
bool will_page_pool_test(const will_pool_bitmap_t *, unsigned page);
unsigned will_page_pool_count(const will_pool_bitmap_t *);

bool will_page_pool_guarded_range(const will_page_pool_t *);
bool will_page_pool_end_scope(will_page_pool_t *);

bool will_page_pool_copy_live(will_page_pool_t *,unsigned page,uint32_t offset,void *private_buffer,size_t n,bool write);

bool will_page_pool_private_buffer(const will_page_pool_t *,const void *,size_t);
