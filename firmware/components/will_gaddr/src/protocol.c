#include "gaddr_internal.h"
#include "willos/common/endian.h"

enum { REQUEST_BYTES = 20, RESULT_BYTES = 6 };

static const will_status_t outcomes[] = {
    WILL_OK,           WILL_ERR_INVALID, WILL_ERR_BUSY, WILL_ERR_OFFLINE,
    WILL_ERR_REJECTED, WILL_ERR_STALE,   WILL_ERR_IO,
};

static will_status_t link_status(will_wcp_status_t status) {
    switch (status) {
    case WILL_WCP_OK:
        return WILL_OK;
    case WILL_WCP_INVALID:
        return WILL_ERR_INVALID;
    case WILL_WCP_BUSY:
        return WILL_ERR_BUSY;
    case WILL_WCP_OFFLINE:
        return WILL_ERR_OFFLINE;
    case WILL_WCP_REJECTED:
        return WILL_ERR_REJECTED;
    default:
        return WILL_ERR_IO;
    }
}

static void complete(will_gaddr_space_t *space, will_status_t status) {
    space->pending.result = status;
    space->completed = true;
}

static void decide(page_request_t *request, will_status_t status) {
    request->result = status;
    request->reply = true;
}

static bool allowed(will_addr_op_t op, uint32_t bytes,
                    const will_page_entry_t *entry, uint8_t peer) {
    if (op == WILL_ADDR_ALLOC)
        return entry->state == WILL_PAGE_FREE;
    if (entry->state != WILL_PAGE_ALLOCATED || entry->bytes != bytes)
        return false;
    if (op == WILL_ADDR_MOVE)
        return bytes && entry->owner != peer;
    return op == WILL_ADDR_FREE && entry->owner == peer;
}

static void enqueue(will_gaddr_space_t *space, will_node_id_t peer,
                    page_request_t request) {
    page_request_t *record = &space->clients[peer];
    *record = request;
    will_page_entry_t entry;
    will_status_t status = will_gaddr_query(space, request.page, &entry);
    if (status != WILL_OK) {
        decide(record, status);
        return;
    }
    if (entry.view != request.view || entry.generation != request.generation ||
        entry.ownership != request.ownership) {
        decide(record, WILL_ERR_STALE);
        return;
    }
    if (!will_txn_ready(space->txn) || space->active) {
        decide(record, WILL_ERR_BUSY);
        return;
    }
    if (!allowed(request.op, request.bytes, &entry, peer) ||
        request.bytes > space->page_size) {
        decide(record, WILL_ERR_REJECTED);
        return;
    }
    status = link_status(will_txn_change(
        space->txn, request.page, request.op == WILL_ADDR_FREE ? 0 : peer,
        request.generation, request.ownership, request.bytes, request.timeout));
    if (status == WILL_OK)
        space->active = peer;
    else
        decide(record, status);
}

static bool receive_request(will_wcp_t *net, const will_wcp_message_t *msg,
                            void *ctx) {
    will_gaddr_space_t *space = ctx;
    const will_member_view_t *view = will_txn_view(space->txn);
    if (msg->length != REQUEST_BYTES || !msg->transaction ||
        !(will_member_bit(msg->peer) & view->roster) ||
        msg->data[10] >= WILL_TXN_RESOURCES || msg->data[11] > WILL_ADDR_MOVE)
        return false;
    will_wcp_node_status_t node;
    if (!will_wcp_node_status(net, msg->peer, &node) || !node.online ||
        !node.epoch || node.epoch != view->epoch[msg->peer])
        return false;
    page_request_t request = {
        .source_epoch = node.epoch,
        .id = msg->transaction,
        .view = will_read_le(msg->data, 4),
        .generation = will_read_le(msg->data + 4, 4),
        .timeout = will_read_le(msg->data + 8, 2),
        .page = msg->data[10],
        .op = msg->data[11],
        .bytes = will_read_le(msg->data + 12, 4),
        .ownership = will_read_le(msg->data + 16, 4),
    };
    if (!request.timeout)
        return false;
    page_request_t *record = &space->clients[msg->peer];
    if (record->source_epoch == node.epoch && request.id <= record->id) {
        if (request.id != record->id || request.view != record->view ||
            request.page != record->page || request.op != record->op ||
            request.bytes != record->bytes ||
            request.ownership != record->ownership ||
            request.generation != record->generation)
            return false;
        if (space->active != msg->peer)
            record->reply = true;
        return true;
    }
    if (space->active == msg->peer)
        return false;
    enqueue(space, msg->peer, request);
    return true;
}

static bool receive_result(will_wcp_t *net, const will_wcp_message_t *msg,
                           void *ctx) {
    will_gaddr_space_t *space = ctx;
    if (msg->peer != space->master || msg->length != RESULT_BYTES ||
        msg->data[5] >= sizeof(outcomes) / sizeof(outcomes[0]))
        return false;
    const page_request_t *pending = &space->pending;
    if (space->done && !space->completed &&
        will_wcp_service_now_ms(net, space->now) < space->deadline &&
        msg->transaction == pending->id &&
        will_read_le(msg->data, 4) == pending->view &&
        msg->data[4] == pending->page)
        complete(space, outcomes[msg->data[5]]);
    return true;
}

bool gaddr_register(will_gaddr_space_t *space) {
    if (space->local == space->master)
        return will_wcp_register(space->net, WILL_WCP_ADDR_REQ, receive_request,
                                 space);
    return will_wcp_register(space->net, WILL_WCP_ADDR_RESULT, receive_result,
                             space);
}

static void poll_master(will_gaddr_space_t *space,
                        const will_member_view_t *view) {
    if (space->active && will_txn_state(space->txn) != WILL_TXN_PREPARING) {
        page_request_t *active = &space->clients[space->active];
        if (will_txn_state(space->txn) != WILL_TXN_COMMITTED ||
            active->view != view->version || will_txn_ready(space->txn)) {
            will_status_t status =
                active->view != view->version ? WILL_ERR_STALE
                : will_txn_state(space->txn) == WILL_TXN_COMMITTED
                    ? WILL_OK
                    : WILL_ERR_REJECTED;
            decide(active, status);
            space->active = 0;
        }
    }
    for (will_node_id_t peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer) {
        page_request_t *request = &space->clients[peer];
        if (!request->reply)
            continue;
        if (peer == space->local) {
            if (space->done && space->pending.id == request->id)
                complete(space, request->result);
            request->reply = false;
            continue;
        }
        if (view->epoch[peer] != request->source_epoch) {
            request->reply = false;
            continue;
        }
        uint8_t data[RESULT_BYTES] = {0};
        will_write_le(data, request->view, 4);
        data[4] = (uint8_t)request->page;
        for (uint8_t code = 0; code < sizeof(outcomes) / sizeof(outcomes[0]);
             ++code)
            if (outcomes[code] == request->result)
                data[5] = code;
        const will_wcp_options_t options = {WILL_WCP_P0, true, request->id};
        will_wcp_status_t status =
            will_wcp_send(space->net, peer, WILL_WCP_ADDR_RESULT, data,
                          sizeof(data), &options, NULL, NULL, NULL);
        if (status != WILL_WCP_BUSY)
            request->reply = false;
    }
}

void will_gaddr_poll(will_gaddr_space_t *space, uint64_t now) {
    if (!space || now < space->now)
        return;
    space->now = now;
    now = will_wcp_service_now_ms(space->net, now);
    const will_member_view_t *view = will_txn_view(space->txn);
    if (space->local == space->master)
        poll_master(space, view);
    if (!space->done)
        return;
    if (!will_txn_view_ready(space->txn))
        complete(space, WILL_ERR_OFFLINE);
    else if (view->version != space->pending.view ||
             view->epoch[space->master] != space->requested_master_epoch)
        complete(space, WILL_ERR_STALE);
    else if (!space->completed && now >= space->deadline)
        complete(space, WILL_ERR_TIMEOUT);
    if (space->completed) {
        /* A blocked transport may still hold an unsent request. */
        will_wcp_cancel(space->net, space->ticket);
        space->ticket = 0;
        will_gaddr_done_t done = space->done;
        space->done = NULL;
        space->completed = false;
        done(space->pending.result, space->pending.page, space->done_ctx);
    }
}

will_status_t will_gaddr_request(will_gaddr_space_t *space, will_page_id_t page,
                                 bool claim, const will_page_entry_t *expected,
                                 uint16_t timeout, will_gaddr_done_t done,
                                 void *ctx) {
    return will_gaddr_change(space, page,
                             claim ? WILL_ADDR_ALLOC : WILL_ADDR_FREE, 0,
                             expected, timeout, done, ctx);
}
will_status_t will_gaddr_change(will_gaddr_space_t *space, will_page_id_t page,
                                will_addr_op_t op, uint32_t bytes,
                                const will_page_entry_t *expected,
                                uint16_t timeout, will_gaddr_done_t done,
                                void *ctx) {
    if (!space || bytes > space->page_size || !expected || !timeout || !done ||
        page >= WILL_TXN_RESOURCES)
        return WILL_ERR_INVALID;
    uint64_t now = will_wcp_service_now_ms(space->net, space->now);
    if (UINT64_MAX - now < timeout)
        return WILL_ERR_INVALID;
    if (space->done || space->next_id == UINT32_MAX ||
        space->active == space->local)
        return WILL_ERR_BUSY;
    will_page_entry_t entry;
    will_status_t status = will_gaddr_query(space, page, &entry);
    if (status != WILL_OK)
        return status;
    if (entry.master_epoch != expected->master_epoch ||
        entry.view != expected->view ||
        entry.generation != expected->generation ||
        entry.ownership != expected->ownership)
        return WILL_ERR_STALE;
    if (!allowed(op, bytes, &entry, space->local))
        return WILL_ERR_REJECTED;
    page_request_t request = {
        .source_epoch = will_wcp_epoch(space->net),
        .id = ++space->next_id,
        .view = entry.view,
        .generation = entry.generation,
        .page = page,
        .op = op,
        .bytes = bytes,
        .ownership = entry.ownership,
        .timeout = timeout,
    };
    if (space->local == space->master) {
        enqueue(space, space->local, request);
    } else {
        uint8_t data[REQUEST_BYTES];
        will_write_le(data, request.view, 4);
        will_write_le(data + 4, request.generation, 4);
        will_write_le(data + 8, request.timeout, 2);
        data[10] = (uint8_t)page;
        data[11] = op;
        will_write_le(data + 12, bytes, 4);
        will_write_le(data + 16, entry.ownership, 4);
        const will_wcp_options_t options = {WILL_WCP_P0, true, request.id};
        status = link_status(
            will_wcp_send(space->net, space->master, WILL_WCP_ADDR_REQ, data,
                          sizeof(data), &options, NULL, NULL, &space->ticket));
        if (status != WILL_OK)
            return status;
    }
    space->pending = request;
    space->deadline = now + timeout;
    space->requested_master_epoch = expected->master_epoch;
    space->done = done;
    space->done_ctx = ctx;
    return WILL_OK;
}
