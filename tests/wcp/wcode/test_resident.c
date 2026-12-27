#include "willos/wcode/cache.h"
#include <assert.h>

typedef struct {
    unsigned mapped, unmapped;
    bool fail_map, fail_unmap;
} mock_t;

static will_status_t map(void *ctx, const will_wcode_storage_t *storage,
                         uintptr_t *handle) {
    mock_t *mock = ctx;
    if (mock->fail_map)
        return WILL_ERR_UNSUPPORTED;
    ++mock->mapped;
    *handle = storage->load_address;
    return WILL_OK;
}

static will_status_t unmap(void *ctx, uintptr_t handle) {
    mock_t *mock = ctx;
    assert(handle == 0x40001000);
    if (mock->fail_unmap)
        return WILL_ERR_IO;
    ++mock->unmapped;
    return WILL_OK;
}

int main(void) {
    mock_t mock = {.fail_map = true};
    const will_wcode_mapper_t mapper = {&mock, map, unmap};
    will_wcode_cache_t *cache = will_wcode_cache_create(&mapper);
    assert(cache);
    const will_code_unit_t unit = {
        .id = 12,
        .version = 4,
        .abi = 1,
        .provider = 2,
        .byte_size = 200,
        .build_id = {1},
        .sha256 = {1},
        .logical_address = 0x1000,
    };
    const will_wcode_storage_t storage = {0, 20, 0x40001000, 0x40001002};
    will_wcode_resident_t result;
    assert(will_wcode_install(cache, &unit, &storage) == WILL_ERR_UNSUPPORTED);
    assert(will_wcode_resident(cache, 12, &result) == WILL_ERR_NOT_FOUND);
    mock.fail_map = false;
    assert(will_wcode_install(cache, &unit, &storage) == WILL_OK);
    assert(will_wcode_install(cache, &unit, &storage) == WILL_OK &&
           mock.mapped == 1);
    will_code_unit_t other = unit;
    other.id = 13;
    assert(will_wcode_install(cache, &other, &storage) == WILL_ERR_BUSY);
    uint32_t address;
    will_wcode_pin_t a, b;
    assert(will_wcode_pin(cache, 12, 3, &a, &address) == WILL_ERR_STALE);
    assert(will_wcode_pin(cache, 12, 4, &a, &address) == WILL_OK);
    assert(will_wcode_pin(cache, 12, 4, &b, &address) == WILL_OK);
    assert(a != b && address == storage.entry_address);
    assert(will_wcode_resident(cache, 12, &result) == WILL_OK &&
           result.pins == 2);
    assert(will_wcode_cache_destroy(cache) == WILL_ERR_BUSY);
    assert(will_wcode_evict(cache, 12) == WILL_ERR_BUSY);
    assert(will_wcode_unpin(cache, a) == WILL_OK);
    assert(will_wcode_unpin(cache, a) == WILL_ERR_NOT_FOUND);
    assert(will_wcode_evict(cache, 12) == WILL_ERR_BUSY);
    assert(will_wcode_unpin(cache, b) == WILL_OK);
    mock.fail_unmap = true;
    assert(will_wcode_evict(cache, 12) == WILL_ERR_IO);
    assert(will_wcode_resident(cache, 12, &result) == WILL_OK);
    mock.fail_unmap = false;
    assert(will_wcode_cache_destroy(cache) == WILL_OK && mock.unmapped == 1);
}
