#include "willos/wcode/catalog.h"

static bool present(const uint8_t *bytes, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (bytes[i])
            return true;
    return false;
}

const will_code_unit_t *will_wcode_unit(const will_code_catalog_t *catalog,
                                        will_code_unit_id_t id) {
    if (!catalog || !catalog->units)
        return NULL;
    size_t lo = 0, hi = catalog->unit_count;
    while (lo < hi) {
        size_t i = lo + (hi - lo) / 2;
        const will_code_unit_t *unit = &catalog->units[i];
        if (unit->id == id)
            return unit;
        if (unit->id < id)
            lo = i + 1;
        else
            hi = i;
    }
    return NULL;
}

const will_code_function_t *
will_wcode_function(const will_code_catalog_t *catalog, will_function_id_t id) {
    if (!catalog || !catalog->functions)
        return NULL;
    size_t lo = 0, hi = catalog->function_count;
    while (lo < hi) {
        size_t i = lo + (hi - lo) / 2;
        const will_code_function_t *function = &catalog->functions[i];
        if (function->id == id)
            return function;
        if (function->id < id)
            lo = i + 1;
        else
            hi = i;
    }
    return NULL;
}

will_status_t will_wcode_catalog_validate(const will_code_catalog_t *catalog) {
    if (!catalog || !catalog->units || !catalog->functions ||
        !catalog->unit_count || catalog->unit_count > WILL_WCODE_MAX_UNITS ||
        !catalog->function_count ||
        catalog->function_count > WILL_WCODE_MAX_FUNCTIONS)
        return WILL_ERR_INVALID;
    for (size_t i = 0; i < catalog->unit_count; ++i) {
        const will_code_unit_t *unit = &catalog->units[i];
        if (!unit->id || (i && catalog->units[i - 1].id >= unit->id) ||
            !unit->provider || !unit->abi || !unit->version ||
            !unit->byte_size ||
            UINT64_MAX - unit->logical_address < unit->byte_size - 1 ||
            !present(unit->sha256, sizeof(unit->sha256)) ||
            !present(unit->build_id, sizeof(unit->build_id)))
            return WILL_ERR_INVALID;
        const uint64_t end = unit->logical_address + (unit->byte_size - 1);
        for (size_t j = 0; j < i; ++j) {
            const will_code_unit_t *other = &catalog->units[j];
            if (unit->logical_address <=
                    other->logical_address + (other->byte_size - 1) &&
                other->logical_address <= end)
                return WILL_ERR_REJECTED;
        }
    }
    for (size_t i = 0; i < catalog->function_count; ++i) {
        const will_code_function_t *function = &catalog->functions[i];
        if (!function->id ||
            (i && catalog->functions[i - 1].id >= function->id) ||
            !function->symbol || !function->symbol[0] ||
            function->dependency_count > WILL_WCODE_MAX_FUNCTIONS ||
            (function->dependency_count && !function->dependencies))
            return WILL_ERR_INVALID;
        if (!will_wcode_unit(catalog, function->unit))
            return WILL_ERR_NOT_FOUND;
        for (size_t j = 0; j < function->dependency_count; ++j) {
            const will_code_dependency_t *dependency =
                &function->dependencies[j];
            if (!dependency->function || !dependency->version)
                return WILL_ERR_INVALID;
            if (!will_wcode_function(catalog, dependency->function))
                return WILL_ERR_NOT_FOUND;
        }
    }
    return WILL_OK;
}

typedef struct {
    const will_code_catalog_t *catalog;
    const will_code_unit_t *result[WILL_WCODE_MAX_UNITS];
    uint32_t active, done;
    uint16_t abi;
    size_t count;
} closure_t;

/* The graph is traversed per code unit. Include dependencies of every exported
 * function in a unit because the complete relocatable object is loaded. */
static will_status_t visit(closure_t *walk, const will_code_unit_t *unit,
                           will_version_t version) {
    if (unit->version != version)
        return WILL_ERR_STALE;
    if (unit->abi != walk->abi)
        return WILL_ERR_UNSUPPORTED;
    uint32_t bit = UINT32_C(1) << (unit - walk->catalog->units);
    if (walk->active & bit)
        return WILL_ERR_REJECTED;
    if (walk->done & bit)
        return WILL_OK;
    walk->active |= bit;
    for (size_t i = 0; i < walk->catalog->function_count; ++i) {
        const will_code_function_t *function = &walk->catalog->functions[i];
        if (function->unit != unit->id)
            continue;
        for (size_t j = 0; j < function->dependency_count; ++j) {
            const will_code_dependency_t *dep = &function->dependencies[j];
            const will_code_function_t *target =
                will_wcode_function(walk->catalog, dep->function);
            if (!target)
                return WILL_ERR_NOT_FOUND;
            const will_code_unit_t *other =
                will_wcode_unit(walk->catalog, target->unit);
            if (!other)
                return WILL_ERR_NOT_FOUND;
            if (other == unit) {
                if (dep->version != unit->version)
                    return WILL_ERR_STALE;
                continue;
            }
            will_status_t status = visit(walk, other, dep->version);
            if (status != WILL_OK)
                return status;
        }
    }
    walk->active &= ~bit;
    walk->done |= bit;
    walk->result[walk->count++] = unit;
    return WILL_OK;
}

will_status_t will_wcode_closure(const will_code_catalog_t *catalog,
                                 will_function_id_t entry,
                                 will_version_t version, uint16_t abi,
                                 const will_code_unit_t **out, size_t capacity,
                                 size_t *count) {
    if (!catalog || !out || !count || !version || !abi ||
        catalog->unit_count > WILL_WCODE_MAX_UNITS ||
        catalog->function_count > WILL_WCODE_MAX_FUNCTIONS)
        return WILL_ERR_INVALID;
    const will_code_function_t *function = will_wcode_function(catalog, entry);
    const will_code_unit_t *unit =
        function ? will_wcode_unit(catalog, function->unit) : NULL;
    if (!unit)
        return WILL_ERR_NOT_FOUND;
    closure_t walk = {.catalog = catalog, .abi = abi};
    will_status_t status = visit(&walk, unit, version);
    if (status != WILL_OK)
        return status;
    if (walk.count > capacity)
        return WILL_ERR_NO_SPACE;
    for (size_t i = 0; i < walk.count; ++i)
        out[i] = walk.result[i];
    *count = walk.count;
    return WILL_OK;
}
