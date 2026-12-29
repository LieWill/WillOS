#pragma once
#include <stdint.h>

/* The low word is the circular serial. Retain a high-word witness in
 * evidence and requests so that an entire missed lap cannot look fresh. */
static inline int will_peer_serial_order(uint32_t old, uint32_t next) {
    uint16_t delta=(uint16_t)(next-old);
    if (next==old) return 0;
    if (next<old) return -1;
    if (next-old>=32768u || !delta || delta>=32768u) return -2;
    return 1;
}
