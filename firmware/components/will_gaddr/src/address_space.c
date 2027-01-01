#include "gaddr_internal.h"
#include "willos/mm/local.h"
#include <stdlib.h>
#ifdef ESP_PLATFORM
#include "soc/soc.h"
#endif

will_gaddr_space_t *will_gaddr_create(will_wcp_t *net, will_txn_t *txn,
                                      will_gaddr_t base, uint32_t page_size) {
    const will_member_view_t *view = will_txn_view(txn);
    if (!net || !view || !page_size || (page_size & (page_size - 1)) ||
        base % page_size ||
        UINT64_MAX - base < (uint64_t)page_size * WILL_TXN_RESOURCES - 1)
        return NULL;
#ifdef ESP_PLATFORM
    /* Internal RAM includes every task stack and the reserved private heap. */
    if (base < SOC_DRAM_HIGH &&
        base + (uint64_t)page_size * WILL_TXN_RESOURCES - 1 >= SOC_DRAM_LOW)
        return NULL;
#endif
    if (will_local_overlaps(
            base, base + (uint64_t)page_size * WILL_TXN_RESOURCES - 1))
        return NULL;
    will_gaddr_space_t *space = calloc(1, sizeof(*space));
    if (!space)
        return NULL;
    space->net = net;
    space->txn = txn;
    space->local = will_wcp_local_id(net);
    space->was_leader = space->local == view->leader.leader_id;
    space->base = base;
    space->page_size = page_size;
    space->page_shift = (uint8_t)__builtin_ctz(page_size);
    if (!gaddr_register(space)) {
        free(space);
        return NULL;
    }
    if (!will_txn_bind_layout(txn, net, base, page_size)) {
        will_gaddr_destroy(space);
        return NULL;
    }
    return space;
}

void will_gaddr_destroy(will_gaddr_space_t *space) {
    if (!space)
        return;
    will_wcp_register(space->net, WILL_WCP_ADDR_REQ, NULL, NULL);
    will_wcp_register(space->net, WILL_WCP_ADDR_RESULT, NULL, NULL);
    for (unsigned i = 0; i < GADDR_CALLS; ++i) {
        gaddr_call_t *call = &space->calls[i];
        will_wcp_cancel(space->net, call->ticket);
        if (call->done && call->pending.staged && space->discard)
            space->discard(space->publisher, call->pending.page);
        if (call->done)
            call->done(WILL_ERR_CANCELLED, call->pending.page, call->done_ctx);
    }
    free(space);
}

bool will_gaddr_page_base(const will_gaddr_space_t *space, will_page_id_t page,
                          will_gaddr_t *out) {
    if (!space || !out || page >= WILL_TXN_RESOURCES)
        return false;
    *out = space->base + (uint64_t)page * space->page_size;
    return true;
}

bool will_gaddr_locate(const will_gaddr_space_t *space, will_gaddr_t address,
                       will_page_id_t *page, uint32_t *offset) {
    if (!space || !page || !offset || address < space->base)
        return false;
    uint64_t relative = address - space->base;
    uint64_t index = relative >> space->page_shift;
    if (index >= WILL_TXN_RESOURCES)
        return false;
    *page = (will_page_id_t)index;
    *offset = (uint32_t)(relative & ((uint64_t)space->page_size - 1));
    return true;
}

uint32_t will_gaddr_page_size(const will_gaddr_space_t *space) {
    return space ? space->page_size : 0;
}
