#ifndef WILLOS_MM_EXTENT_H
#define WILLOS_MM_EXTENT_H
#include <stdint.h>
#include <stdlib.h>

/* Private storage for a whole allocation. Only publish by moving a complete
 * extent into an owner slot. No caller may retain a pointer after release. */
typedef struct {
    uint8_t *data;
    uint32_t size;
} will_mm_extent_t;
static inline will_mm_extent_t will_mm_reserve(uint32_t size) {
    uint8_t *data = size ? calloc(1, size) : NULL;
    return (will_mm_extent_t){data, data ? size : 0};
}
static inline void will_mm_release(will_mm_extent_t *extent) {
    free(extent->data);
    *extent = (will_mm_extent_t){0};
}
#endif
