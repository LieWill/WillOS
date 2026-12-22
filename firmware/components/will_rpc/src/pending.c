#include "rpc_internal.h"

void rpc_complete(pending_t *p, will_wcp_rpc_result_t result,
                  const uint8_t *data, size_t size) {
    will_wcp_rpc_done_t done = p->done;
    void *ctx = p->ctx;
    if (result == WILL_WCP_RPC_OK)
        ++p->owner->stats.ok;
    else {
        ++p->owner->stats.failed;
        if (result == WILL_WCP_RPC_TIMEOUT)
            ++p->owner->stats.timed_out;
    }
    will_wcp_t *wcp = p->owner->wcp;
    uint32_t ticket = p->ticket;
    p->id = 0;
    p->ticket = 0;
    if (ticket)
        will_wcp_cancel(wcp, ticket);
    done(result, data, size, ctx);
}

void will_wcp_rpc_stats(const will_wcp_rpc_t *rpc, will_wcp_rpc_stats_t *out) {
    if (rpc && out)
        *out = rpc->stats;
}
