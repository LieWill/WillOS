#ifndef WILLOS_COMMON_TYPES_H
#define WILLOS_COMMON_TYPES_H

#include <stdbool.h>
#include <stdint.h>

/* Node zero is unassigned. Epoch zero denotes an unknown session.
 * Request IDs are scoped to their issuing node, epoch and service. */
typedef uint8_t will_node_id_t;
typedef uint32_t will_request_id_t;
typedef uint64_t will_epoch_t;
typedef uint32_t will_version_t;
typedef uint64_t will_gaddr_t;
typedef uint32_t will_page_id_t;
typedef uint32_t will_capabilities_t;

typedef struct {
    uint32_t offset, length;
} will_range_t;

/* A range represents a nonempty half-open interval within a byte extent. */
static inline bool will_range_valid(will_range_t range, uint32_t extent) {
    return range.length && range.offset <= extent &&
           range.length <= extent - range.offset;
}

#endif
