#include "gaddr_internal.h"
_Static_assert(WILL_TXN_RESOURCES <= WILL_PAGE_BITMAP_PAGES, "Free bitmap too small");

will_status_t will_gaddr_anchor(const will_gaddr_space_t *space,
                               will_page_id_t page, will_page_entry_t *out) {
    if (!space || !out || page >= WILL_TXN_RESOURCES)
        return WILL_ERR_INVALID;
    const will_member_view_t *view = will_txn_view(space->txn);
    if (!will_txn_view_ready(space->txn))
        return WILL_ERR_OFFLINE;
    will_resource_t entry;
    will_page_state_t state;
    will_node_id_t next_owner;
    if (will_txn_pending(space->txn, page, &entry, &next_owner))
        state = !next_owner   ? WILL_PAGE_RELEASING
                : entry.owner ? WILL_PAGE_MIGRATING
                              : WILL_PAGE_RESERVED;
    else if (!will_txn_get(space->txn, page, &entry))
        return WILL_ERR_BUSY;
    else
        state = entry.owner ? WILL_PAGE_ALLOCATED : WILL_PAGE_FREE;
    *out = (will_page_entry_t){
        .owner = entry.owner,
        .leader = view->leader,
        .master_epoch = view->epoch[view->leader.leader_id],
        .view = view->version,
        .generation = entry.generation,
        .ownership = entry.ownership,
        .bytes = entry.bytes,
        .state = state,
    };
    return WILL_OK;
}

void will_gaddr_route_hook(will_gaddr_space_t *s,
    void (*fn)(void *, will_page_id_t, will_page_entry_t *), void *ctx) {
    s->route = fn;
    s->route_ctx = ctx;
}

will_status_t will_gaddr_query(const will_gaddr_space_t *s, will_page_id_t p,
                               will_page_entry_t *e) {
    will_status_t rc = will_gaddr_anchor(s, p, e);
    if (rc == WILL_OK && s->route) s->route(s->route_ctx, p, e);
    return rc;
}

will_status_t will_gaddr_free_bitmap(const will_gaddr_space_t *space,
                                     will_page_bitmap_t *out) {
    if (!space || !out)
        return WILL_ERR_INVALID;
    will_page_bitmap_t mask = {0};
    for (will_page_id_t page = 0; page < WILL_TXN_RESOURCES; ++page) {
        will_page_entry_t entry;
        will_status_t status = will_gaddr_query(space, page, &entry);
        if (status != WILL_OK)
            return status;
        if (entry.state == WILL_PAGE_FREE && entry.generation != UINT32_MAX)
            will_page_bitmap_set(&mask, page);
    }
    *out = mask;
    return WILL_OK;
}
