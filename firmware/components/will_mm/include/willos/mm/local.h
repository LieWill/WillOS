#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#define WILL_LOCAL_SLOTS CONFIG_WILL_LOCAL_SLOTS
#else
#define WILL_LOCAL_SLOTS 4
#endif
enum { WILL_LOCAL_SLOT_BYTES = 4096 };
/* Per-device private heap. A slot is never registered with WCP or WDSM.
 * Allocation and release are thread safe. Only the owner releases a slot. */
void *will_local_alloc(size_t bytes);
bool will_local_free(void *ptr);
bool will_local_overlaps(uint64_t first, uint64_t last);
bool will_local_contains(const void *ptr);
