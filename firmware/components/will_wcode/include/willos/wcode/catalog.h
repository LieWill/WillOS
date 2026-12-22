#ifndef WILLOS_WCODE_CATALOG_H
#define WILLOS_WCODE_CATALOG_H

#include "willos/common/status.h"
#include "willos/common/types.h"
#include <stddef.h>

enum {
    WILL_WCODE_MAX_UNITS = 32,
    WILL_WCODE_MAX_FUNCTIONS = 64,
    WILL_WCODE_BUILD_ID_BYTES = 16,
    WILL_WCODE_DIGEST_BYTES = 32
};

typedef uint32_t will_function_id_t;
typedef uint32_t will_code_unit_id_t;

typedef struct {
    will_code_unit_id_t id;
    will_node_id_t provider;
    uint16_t abi;
    will_version_t version;
    will_gaddr_t logical_address;
    uint32_t byte_size;
    uint8_t build_id[WILL_WCODE_BUILD_ID_BYTES];
    uint8_t sha256[WILL_WCODE_DIGEST_BYTES];
} will_code_unit_t;

typedef struct {
    will_function_id_t function;
    will_version_t version;
} will_code_dependency_t;

typedef struct {
    will_function_id_t id;
    will_code_unit_id_t unit;
    const char *symbol;
    const will_code_dependency_t *dependencies;
    size_t dependency_count;
} will_code_function_t;

typedef struct {
    const will_code_unit_t *units;
    const will_code_function_t *functions;
    size_t unit_count, function_count;
} will_code_catalog_t;

/* Tables and nested strings/arrays are immutable, owned by the caller.
 * Sorted unique IDs enable bounded lookup. Safe for concurrent readers.
 * No API blocks or allocates. Validate once before querying the catalog. */
will_status_t will_wcode_catalog_validate(const will_code_catalog_t *);
const will_code_unit_t *will_wcode_unit(const will_code_catalog_t *,
                                        will_code_unit_id_t);
const will_code_function_t *will_wcode_function(const will_code_catalog_t *,
                                                will_function_id_t);
/* Return unique units in dependency-first order. The returned pointers borrow
 * the catalog. Cycles are rejected. A failure leaves output and count intact.
 */
will_status_t will_wcode_closure(const will_code_catalog_t *,
                                 will_function_id_t entry,
                                 will_version_t version, uint16_t abi,
                                 const will_code_unit_t **out, size_t capacity,
                                 size_t *count);

#endif
