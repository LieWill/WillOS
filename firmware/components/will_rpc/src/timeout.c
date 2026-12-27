#include "rpc_internal.h"

void will_wcp_rpc_poll(will_wcp_rpc_t *rpc, uint64_t now) {
    if (!rpc || now < rpc->now)
        return;
    rpc->now = now;
    now = will_wcp_service_now_ms(rpc->wcp, now);
    for (unsigned i = 0; i < PENDING_COUNT; ++i) {
        pending_t *p = &rpc->pending[i];
        will_wcp_node_status_t node;
        if (p->id && now >= p->deadline)
            rpc_complete(p, WILL_WCP_RPC_TIMEOUT, NULL, 0);
        else if (p->id && (!will_wcp_node_status(rpc->wcp, p->peer, &node) ||
                           !node.online || node.epoch != p->epoch))
            rpc_complete(p, WILL_WCP_RPC_LINK, NULL, 0);
    }
}

uint64_t will_rpc_deadline_ms(const will_wcp_rpc_t *s) {
    if (!s)
        return UINT64_MAX;
    uint64_t next=UINT64_MAX;
    for (unsigned i=0;i<PENDING_COUNT;i++)
        if(s->pending[i].id && s->pending[i].deadline<next)
            next=s->pending[i].deadline;
    return next;
}
