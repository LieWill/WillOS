#ifndef WILLOS_RUNTIME_TRANSPORT_H
#define WILLOS_RUNTIME_TRANSPORT_H

#include "willos/runtime/runtime.h"

/* For transport adapters. First drive WCP receive and poll on the owner task.
 * Then call runtime update with the same monotonic time. */
will_wcp_t *will_runtime_transport(const will_runtime_t *);
void will_runtime_update(will_runtime_t *, uint64_t now_ms);


uint64_t will_runtime_deadline_ms(const will_runtime_t *);
#endif
