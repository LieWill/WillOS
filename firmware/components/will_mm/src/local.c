#include "willos/mm/local.h"
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
/* Ordinary BSS stays in internal DRAM on C61. */
static _Alignas(
    max_align_t) unsigned char pool[WILL_LOCAL_SLOTS][WILL_LOCAL_SLOT_BYTES];
bool will_local_overlaps(uint64_t first, uint64_t last) {
    return first <= (uintptr_t)pool + sizeof(pool) - 1 &&
           last >= (uintptr_t)pool;
}
static atomic_bool used[WILL_LOCAL_SLOTS];

void *will_local_alloc(size_t bytes) {
    if (!bytes || bytes > WILL_LOCAL_SLOT_BYTES)
        return NULL;
    for (unsigned i = 0; i < WILL_LOCAL_SLOTS; i++) {
        bool empty = false;
        if (atomic_compare_exchange_strong(&used[i], &empty, true))
            return memset(pool[i], 0, WILL_LOCAL_SLOT_BYTES);
    }
    return NULL;
}
bool will_local_contains(const void *p) {
    return (uintptr_t)p - (uintptr_t)pool < sizeof(pool);
}
bool will_local_free(void *p) {
    if (!will_local_contains(p))
        return false;
    uintptr_t offset = (uintptr_t)p - (uintptr_t)pool;
    if (offset % WILL_LOCAL_SLOT_BYTES)
        return false;
    return atomic_exchange(&used[offset / WILL_LOCAL_SLOT_BYTES], false);
}
