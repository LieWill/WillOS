#pragma once
#include <stdbool.h>
#include <stdint.h>
/* A later waiter can share an existing owner operation only when its
 * deadline cannot be extended by the earlier operation's full timeout. */
static inline bool will_fault_joinable(uint16_t leader,uint16_t waiter){
    return leader && waiter>=leader;
}
