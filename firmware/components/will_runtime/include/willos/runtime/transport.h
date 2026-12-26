#ifndef WILLOS_RUNTIME_TRANSPORT_H
#define WILLOS_RUNTIME_TRANSPORT_H

#include "willos/runtime/runtime.h"

/* On the owner task, advance WCP with now_ms, deliver received frames,
 * update the runtime with now_ms, then flush WCP. */
will_wcp_t *will_runtime_transport(const will_runtime_t *);
void will_runtime_update(will_runtime_t *, uint64_t now_ms);


uint64_t will_runtime_deadline_ms(const will_runtime_t *);
#endif
