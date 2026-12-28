#pragma once
#include "willos/wcode/catalog.h"

enum {
    WILL_CODE_BASE = 0x43e00000,
    WILL_CODE_SIZE = 65536,
    WILL_CODE_SLOTS = 15
};
typedef struct {
    will_code_unit_t unit; /* byte_size is wire length; digest covers full
                              zero-padded page */
    uint8_t layout[32];
} will_code_page_t;
typedef struct {
    uint32_t id, page_id, offset, version;
} will_code_entry_t;
typedef struct {
    const will_code_page_t *pages;
    const will_code_entry_t *entries;
    unsigned count, functions;
} will_code_manifest_t;
will_status_t will_wcode_manifest_validate(const will_code_manifest_t *);
/* Hash the image's wire bytes followed by zeroes through the end of the page. */
bool will_wcode_page_matches_digest(const will_code_page_t *, const void *,
                                    size_t);
typedef struct {
    void *ctx;
    bool (*read)(void *, unsigned, void *, size_t);
    bool (*write)(void *, unsigned, const void *, size_t);
    bool (*erase)(void *, unsigned, size_t);
    bool (*map_rx)(void *, unsigned, uintptr_t);
    bool (*unmap)(void *, uintptr_t);
    unsigned mappings;
} will_code_backend_t;
typedef struct {
    uint64_t faults, mapping_hits, flash_hits, downloads, bytes, corrupt,
        evictions, unmaps, recovered, writes, erases;
    /* Cumulative wall-clock time for cold-install phases, in microseconds. */
    uint64_t pull_us, erase_us, write_us, verify_us, commit_us, map_us;
} will_code_stats_t;
typedef struct will_code_space will_code_space_t;
/* Single loader task owns all calls. Manifest and backend context are borrowed.
 * Pull may block on a separate network owner. A successful acquire pins the
 * page. */
typedef will_status_t (*will_code_pull_t)(void *, const will_code_page_t *,
                                          unsigned, void *, unsigned);
will_code_space_t *will_wcode_open(const will_code_manifest_t *,
                                   will_code_backend_t);
will_status_t will_wcode_close(will_code_space_t *);
const will_code_page_t *will_wcode_lookup(const will_code_manifest_t *,
                                          uintptr_t);
will_status_t will_wcode_resolve(const will_code_manifest_t *, uint32_t,
                                 uint32_t, uintptr_t *);
will_status_t will_wcode_acquire_page(will_code_space_t *, uintptr_t,
                                      will_code_pull_t, void *, unsigned);
will_status_t will_wcode_release_page(will_code_space_t *, uintptr_t);
will_status_t will_wcode_evict_page(will_code_space_t *, uint32_t);
will_code_stats_t will_wcode_stats(const will_code_space_t *);
/* Soft preference, bit i corresponds to virtual page i. Pins always win. */
void will_wcode_prefer(will_code_space_t *, uint32_t mask);
will_status_t will_wcode_unmap_idle(will_code_space_t *);
/* Snapshot and pin all warm mappings before a direct execution scope.
 * Caller must provide at least backend.mappings entries. */
unsigned will_wcode_pin_mapped(will_code_space_t *, uintptr_t *, unsigned);
