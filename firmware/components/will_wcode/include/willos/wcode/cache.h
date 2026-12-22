#ifndef WILLOS_WCODE_CACHE_H
#define WILLOS_WCODE_CACHE_H

#include "willos/wcode/catalog.h"

enum { WILL_WCODE_RESIDENT_UNITS = 4, WILL_WCODE_MAX_PINS = 16 };
typedef struct will_wcode_cache will_wcode_cache_t;
typedef uint32_t will_wcode_pin_t;

typedef struct {
    size_t offset, size;
    uint32_t load_address, entry_address;
} will_wcode_storage_t;

typedef struct {
    void *ctx;
    /* On failure map leaves no live mapping. On unmap failure the mapping
     * remains owned and can be retried. */
    will_status_t (*map)(void *, const will_wcode_storage_t *,
                         uintptr_t *handle);
    will_status_t (*unmap)(void *, uintptr_t handle);
} will_wcode_mapper_t;

typedef struct {
    will_code_unit_t unit;
    will_wcode_storage_t storage;
    unsigned pins;
} will_wcode_resident_t;

/* Cache calls run on one service task. Caller owns the backing store and
 * mapper context. CPU execution must retain a unique pin until it returns. */
will_wcode_cache_t *will_wcode_cache_create(const will_wcode_mapper_t *);
will_status_t will_wcode_cache_destroy(will_wcode_cache_t *);
/* Caller supplies verified, relocated bytes already staged at storage.offset.
 * The executable address established by the mapper must equal load_address. */
will_status_t will_wcode_install(will_wcode_cache_t *, const will_code_unit_t *,
                                 const will_wcode_storage_t *);
will_status_t will_wcode_resident(const will_wcode_cache_t *,
                                  will_code_unit_id_t, will_wcode_resident_t *);
will_status_t will_wcode_pin(will_wcode_cache_t *, will_code_unit_id_t,
                             will_version_t, will_wcode_pin_t *,
                             uint32_t *entry);
will_status_t will_wcode_unpin(will_wcode_cache_t *, will_wcode_pin_t);
will_status_t will_wcode_evict(will_wcode_cache_t *, will_code_unit_id_t);

#endif
