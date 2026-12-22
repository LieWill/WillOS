#include "willos/wcode/cache.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    will_wcode_resident_t resident;
    uintptr_t handle;
} mapping_t;

typedef struct {
    will_wcode_pin_t id;
    mapping_t *mapping;
} pin_t;

struct will_wcode_cache {
    will_wcode_mapper_t mapper;
    mapping_t slots[WILL_WCODE_RESIDENT_UNITS];
    pin_t pins[WILL_WCODE_MAX_PINS];
    will_wcode_pin_t next;
};

static size_t index_of(const will_wcode_cache_t *cache,
                       will_code_unit_id_t id) {
    if (id)
        for (size_t i = 0; i < WILL_WCODE_RESIDENT_UNITS; ++i)
            if (cache->slots[i].resident.unit.id == id)
                return i;
    return WILL_WCODE_RESIDENT_UNITS;
}

will_wcode_cache_t *will_wcode_cache_create(const will_wcode_mapper_t *mapper) {
    if (!mapper || !mapper->map || !mapper->unmap)
        return NULL;
    will_wcode_cache_t *cache = calloc(1, sizeof(*cache));
    if (cache)
        cache->mapper = *mapper;
    return cache;
}

will_status_t will_wcode_cache_destroy(will_wcode_cache_t *cache) {
    if (!cache)
        return WILL_ERR_INVALID;
    for (size_t i = 0; i < WILL_WCODE_RESIDENT_UNITS; ++i)
        if (cache->slots[i].resident.pins)
            return WILL_ERR_BUSY;
    for (size_t i = 0; i < WILL_WCODE_RESIDENT_UNITS; ++i) {
        if (!cache->slots[i].resident.unit.id)
            continue;
        will_status_t status =
            will_wcode_evict(cache, cache->slots[i].resident.unit.id);
        if (status != WILL_OK)
            return status;
    }
    free(cache);
    return WILL_OK;
}

static bool same(const will_wcode_resident_t *have,
                 const will_code_unit_t *unit,
                 const will_wcode_storage_t *storage) {
    const will_code_unit_t *loaded = &have->unit;
    return loaded->version == unit->version &&
           loaded->provider == unit->provider && loaded->abi == unit->abi &&
           loaded->logical_address == unit->logical_address &&
           loaded->byte_size == unit->byte_size &&
           !memcmp(loaded->build_id, unit->build_id,
                   sizeof(loaded->build_id)) &&
           !memcmp(loaded->sha256, unit->sha256, sizeof(loaded->sha256)) &&
           have->storage.offset == storage->offset &&
           have->storage.size == storage->size &&
           have->storage.load_address == storage->load_address &&
           have->storage.entry_address == storage->entry_address;
}

will_status_t will_wcode_install(will_wcode_cache_t *cache,
                                 const will_code_unit_t *unit,
                                 const will_wcode_storage_t *storage) {
    if (!cache || !unit || !unit->id || !unit->version || !unit->abi ||
        !unit->byte_size || !storage || !storage->size ||
        storage->size > SIZE_MAX - storage->offset ||
        storage->size - 1 > UINT32_MAX - storage->load_address ||
        storage->entry_address < storage->load_address ||
        storage->entry_address % 2 ||
        storage->entry_address - storage->load_address >= storage->size)
        return WILL_ERR_INVALID;
    const size_t already = index_of(cache, unit->id);
    if (already < WILL_WCODE_RESIDENT_UNITS)
        return same(&cache->slots[already].resident, unit, storage)
                   ? WILL_OK
                   : WILL_ERR_BUSY;
    mapping_t *slot = NULL;
    for (size_t i = 0; i < WILL_WCODE_RESIDENT_UNITS; ++i) {
        mapping_t *candidate = &cache->slots[i];
        if (!candidate->resident.unit.id) {
            if (!slot)
                slot = candidate;
            continue;
        }
        const will_wcode_storage_t *mapped = &candidate->resident.storage;
        if ((mapped->offset < storage->offset + storage->size &&
             storage->offset < mapped->offset + mapped->size) ||
            ((uint64_t)mapped->load_address <
                 (uint64_t)storage->load_address + storage->size &&
             (uint64_t)storage->load_address <
                 (uint64_t)mapped->load_address + mapped->size))
            return WILL_ERR_BUSY;
    }
    if (!slot)
        return WILL_ERR_NO_SPACE;
    uintptr_t handle = 0;
    will_status_t status =
        cache->mapper.map(cache->mapper.ctx, storage, &handle);
    if (status == WILL_OK)
        *slot = (mapping_t){.resident = {.unit = *unit, .storage = *storage},
                            .handle = handle};
    return status;
}

will_status_t will_wcode_resident(const will_wcode_cache_t *cache,
                                  will_code_unit_id_t id,
                                  will_wcode_resident_t *out) {
    if (!cache || !id || !out)
        return WILL_ERR_INVALID;
    const size_t index = index_of(cache, id);
    if (index == WILL_WCODE_RESIDENT_UNITS)
        return WILL_ERR_NOT_FOUND;
    *out = cache->slots[index].resident;
    return WILL_OK;
}

will_status_t will_wcode_pin(will_wcode_cache_t *cache, will_code_unit_id_t id,
                             will_version_t version, will_wcode_pin_t *pin,
                             uint32_t *entry) {
    if (!cache || !pin || !entry || !id || !version)
        return WILL_ERR_INVALID;
    const size_t index = index_of(cache, id);
    if (index == WILL_WCODE_RESIDENT_UNITS)
        return WILL_ERR_NOT_FOUND;
    mapping_t *mapping = &cache->slots[index];
    if (mapping->resident.unit.version != version)
        return WILL_ERR_STALE;
    if (cache->next == UINT32_MAX)
        return WILL_ERR_NO_SPACE;
    for (size_t i = 0; i < WILL_WCODE_MAX_PINS; ++i) {
        if (cache->pins[i].id)
            continue;
        *pin = ++cache->next;
        *entry = mapping->resident.storage.entry_address;
        cache->pins[i] = (pin_t){*pin, mapping};
        ++mapping->resident.pins;
        return WILL_OK;
    }
    return WILL_ERR_NO_SPACE;
}

will_status_t will_wcode_unpin(will_wcode_cache_t *cache,
                               will_wcode_pin_t pin) {
    if (!cache || !pin)
        return WILL_ERR_INVALID;
    for (size_t i = 0; i < WILL_WCODE_MAX_PINS; ++i) {
        pin_t *lease = &cache->pins[i];
        if (lease->id != pin)
            continue;
        --lease->mapping->resident.pins;
        *lease = (pin_t){0};
        return WILL_OK;
    }
    return WILL_ERR_NOT_FOUND;
}

will_status_t will_wcode_evict(will_wcode_cache_t *cache,
                               will_code_unit_id_t id) {
    if (!cache || !id)
        return WILL_ERR_INVALID;
    const size_t index = index_of(cache, id);
    if (index == WILL_WCODE_RESIDENT_UNITS)
        return WILL_ERR_NOT_FOUND;
    mapping_t *mapping = &cache->slots[index];
    if (mapping->resident.pins)
        return WILL_ERR_BUSY;
    will_status_t status =
        cache->mapper.unmap(cache->mapper.ctx, mapping->handle);
    if (status == WILL_OK)
        *mapping = (mapping_t){0};
    return status;
}
