#include "willos/runtime/access.h"
#include "willos/runtime/transport.h"
#include <stdint.h>

will_status_t will_runtime_access_plan(will_runtime_t *r, const will_access_request_t *q,
                                       will_access_plan_t *out) {
    if (!r || !q || !out || !q->ref.generation || !q->length ||
        q->intent > WILL_ACCESS_EXCLUSIVE || q->offset > UINT32_MAX - q->length ||
        (q->intent == WILL_ACCESS_REGISTERED_APPLY && (!q->method || !q->method_version)))
        return WILL_ERR_INVALID;
    will_runtime_state_t runtime_state=will_runtime_state(r);
    if (runtime_state==WILL_RUNTIME_STOPPING) return WILL_ERR_OFFLINE;
    const will_member_view_t *v = will_runtime_members(r);
    will_gaddr_space_t *directory = will_runtime_addresses(r);
    will_page_id_t page;
    uint32_t offset;
    if (!v || !directory || !will_gaddr_locate(directory, q->ref.address, &page, &offset) || offset)
        return WILL_ERR_INVALID;
    will_page_entry_t e;
    uint8_t local=will_wcp_local_id(will_runtime_transport(r));
    will_status_t token=will_mem_peer_local(will_runtime_memory(r),q->ref,&e);
    bool local_token=token==WILL_OK;
    if (token==WILL_ERR_BUSY) return token;
    if (!local_token && runtime_state!=WILL_RUNTIME_ACTIVE) return WILL_ERR_OFFLINE;
    will_status_t rc = local_token?WILL_OK:will_gaddr_query(directory, page, &e);
    if (rc != WILL_OK)
        return rc;
    if (token!=WILL_ERR_UNSUPPORTED && e.owner==local && !local_token) return token;
    if (e.generation != q->ref.generation)
        return WILL_ERR_STALE;
    if (e.state != WILL_PAGE_OWNED || !e.owner)
        return WILL_ERR_BUSY;
    if (q->offset > e.bytes || q->length > e.bytes - q->offset)
        return WILL_ERR_INVALID;
    will_wcp_t *net = will_runtime_transport(r);
    uint8_t leader = v->leader.leader_id;
    if (!local || local > WILL_WCP_MAX_NODES || !leader || leader > WILL_WCP_MAX_NODES ||
        e.owner > WILL_WCP_MAX_NODES || !v->epoch[e.owner] ||
        (!local_token && !(v->reachable & v->synchronized & v->roster & will_member_bit(e.owner))) ||
        v->epoch[local] != will_wcp_epoch(net) ||
        e.view != v->version || e.leader.term != v->leader.term ||
        e.leader.leader_id != leader || e.master_epoch != v->epoch[leader])
        return WILL_ERR_STALE;
    if (e.owner != local) {
        will_wcp_node_status_t node;
        if (!will_wcp_node_status(net, e.owner, &node) || !node.online ||
            node.epoch != v->epoch[e.owner])
            return WILL_ERR_STALE;
    }
    will_access_route_t route;
    switch (q->intent) {
    case WILL_ACCESS_SNAPSHOT:
        route = local == e.owner ? WILL_ACCESS_LOCAL_READ : WILL_ACCESS_FETCH;
        break;
    case WILL_ACCESS_REGISTERED_APPLY:
        route = local == e.owner ? WILL_ACCESS_LOCAL_METHOD : WILL_ACCESS_OWNER_APPLY;
        break;
    case WILL_ACCESS_LOCAL_WRITE:
        if (local != e.owner)
            return WILL_ERR_REJECTED;
        route = WILL_ACCESS_WRITE;
        break;
    case WILL_ACCESS_EXCLUSIVE:
        route = local == e.owner ? WILL_ACCESS_KEEP_OWNER : WILL_ACCESS_ACQUIRE;
        break;
    default:
        return WILL_ERR_INVALID;
    }
    *out = (will_access_plan_t){.request = *q, .route = route, .requester = local,
        .owner = e.owner, .owner_epoch = v->epoch[e.owner], .leader_epoch = e.master_epoch,
        .view = e.view, .term = e.leader.term, .leader = leader, .ownership = e.ownership};
    return WILL_OK;
}

bool will_access_coalesce(const will_access_plan_t *a, const will_access_plan_t *b,
                          will_access_plan_t *out) {
    if (!a || !b || !out || a->request.intent != WILL_ACCESS_SNAPSHOT ||
        b->request.intent != WILL_ACCESS_SNAPSHOT ||
        !a->request.same_snapshot || !b->request.same_snapshot ||
        a->route != b->route || (a->route != WILL_ACCESS_FETCH && a->route != WILL_ACCESS_LOCAL_READ) ||
        !a->owner_epoch || a->owner_epoch != b->owner_epoch || a->owner != b->owner ||
        a->requester != b->requester || a->view != b->view || a->term != b->term ||
        a->leader != b->leader || a->leader_epoch != b->leader_epoch ||
        a->ownership != b->ownership || a->request.ref.address != b->request.ref.address ||
        a->request.ref.generation != b->request.ref.generation ||
        !a->request.length || !b->request.length ||
        a->request.offset > UINT32_MAX - a->request.length ||
        b->request.offset > UINT32_MAX - b->request.length)
        return false;
    const will_access_plan_t *lo = a, *hi = b;
    if (lo->request.offset > hi->request.offset) { lo = b; hi = a; }
    if (lo->request.offset + lo->request.length != hi->request.offset)
        return false;
    will_access_plan_t merged = *lo;
    merged.request.length = hi->request.offset + hi->request.length - lo->request.offset;
    *out = merged;
    return true;
}

bool will_access_cost(const will_access_plan_t *p, const will_access_cost_hint_t *h,
                      uint64_t now, uint64_t max_age, uint64_t *out) {
    if (!p || !h || !out || !p->owner_epoch || h->observed_ms > now ||
        now - h->observed_ms > max_age || p->requester != h->requester ||
        p->owner != h->owner || p->owner_epoch != h->owner_epoch ||
        p->leader != h->leader || p->leader_epoch != h->leader_epoch ||
        p->view != h->view || p->term != h->term || p->ownership != h->ownership ||
        p->request.ref.generation != h->generation || p->request.ref.address != h->address ||
        p->request.offset != h->offset || p->request.length != h->length ||
        p->request.method != h->method || p->request.method_version != h->method_version || p->route != h->route)
        return false;
    *out = h->total_us;
    return true;
}
