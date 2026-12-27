#ifndef WILLOS_RUNTIME_TRANSPORT_H
#define WILLOS_RUNTIME_TRANSPORT_H

#include "willos/runtime/runtime.h"

/* On the owner task, advance WCP with now_ms, deliver received frames,
 * update the runtime with now_ms, then flush WCP. */
will_wcp_t *will_runtime_transport(const will_runtime_t *);
void will_runtime_update(will_runtime_t *, uint64_t now_ms);

will_txn_t *will_runtime_txn(const will_runtime_t *);
will_wcp_rpc_t *will_runtime_rpc(const will_runtime_t *);
/* Absolute monotonic deadline. Zero means runnable now and UINT64_MAX means
 * that there is no scheduled service work. */
uint64_t will_runtime_deadline_ms(const will_runtime_t *);
#endif
