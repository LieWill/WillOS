#ifndef WILLOS_WCODE_MAPPING_H
#define WILLOS_WCODE_MAPPING_H

#include "willos/port/port.h"
#include "willos/wcode/cache.h"

/* The partition is borrowed for the lifetime of the mapper/cache. */
will_wcode_mapper_t will_wcode_flash_mapper(will_port_store_t *);

#include "willos/wcode/pages.h"
bool will_wcode_flash_backend(will_port_store_t *, will_code_backend_t *);
/* Explicit XIP mapping with the same fixed global VA for cache and
 * verified App-Flash aliases. No automatic exception/PMA hooks. */
bool will_wcode_flash_explicit_backend(will_port_store_t *, will_code_backend_t *,unsigned);
#endif
