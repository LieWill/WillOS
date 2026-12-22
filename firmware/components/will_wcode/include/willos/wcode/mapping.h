#ifndef WILLOS_WCODE_MAPPING_H
#define WILLOS_WCODE_MAPPING_H

#include "willos/port/port.h"
#include "willos/wcode/cache.h"

/* The partition is borrowed for the lifetime of the mapper/cache. */
will_wcode_mapper_t will_wcode_flash_mapper(will_port_store_t *);

#endif
