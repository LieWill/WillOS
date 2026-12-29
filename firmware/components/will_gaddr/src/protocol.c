#include "gaddr_internal.h"
#include <string.h>
#include "willos/common/endian.h"

enum { STAGED = 0x80, REQUEST_BYTES = 20, RESULT_BYTES = 6, RETRY_MS = 10 };

static const will_status_t outcomes[] = {
    WILL_OK,           WILL_ERR_INVALID, WILL_ERR_BUSY, WILL_ERR_OFFLINE,
    WILL_ERR_REJECTED, WILL_ERR_STALE,   WILL_ERR_IO,
    WILL_ERR_TIMEOUT, WILL_ERR_CANCELLED, WILL_ERR_NOT_FOUND, WILL_ERR_NO_SPACE,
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
    case WILL_WCP_TIMEOUT:
        return WILL_ERR_TIMEOUT;
    default:
        return WILL_ERR_IO;
    }
}

static uint64_t retry_due(const will_gaddr_space_t *space, const page_request_t *request) {
    return request->retry_progress != will_wcp_progress(space->net)
               ? 0 : request->retry_at;
}

static void defer(will_gaddr_space_t *space, page_request_t *request, uint64_t now) {
    request->retry_at = UINT64_MAX - now < RETRY_MS ? UINT64_MAX : now + RETRY_MS;
    request->retry_progress = will_wcp_progress(space->net);
}

static will_status_t send_request(will_gaddr_space_t *space, gaddr_call_t *call,
                                  uint64_t now) {
    if (now >= call->deadline)
        return WILL_ERR_TIMEOUT;
    const page_request_t *request = &call->pending;
    uint8_t data[REQUEST_BYTES];
    will_write_le(data, request->view, 4);
    will_write_le(data + 4, request->generation, 4);
    /* Time spent waiting for local queue admission is not a new lease. */
    will_write_le(data + 8, call->deadline - now, 2);
    data[10] = (uint8_t)request->page;
    data[11] = request->op | (request->staged ? STAGED : 0);
    will_write_le(data + 12, request->bytes, 4);
    will_write_le(data + 16, request->ownership, 4);
    const will_wcp_options_t options = {WILL_WCP_P0, true, request->id};
    return link_status(will_wcp_send_prefixed_until(
        space->net, will_txn_view(space->txn)->leader.leader_id, WILL_WCP_ADDR_REQ,
        NULL, 0, data, sizeof(data), &options, call->deadline, NULL, NULL, &call->ticket));
}

static void complete(gaddr_call_t *call, will_status_t status) {
    call->pending.result = status;
    call->completed = true;
}

static void decide(page_request_t *request, will_status_t status) {
    request->result = status;
    request->queued = false;
    request->reply = true;
}

static bool allowed(const will_gaddr_space_t *space, will_addr_op_t op, uint32_t bytes,
                    const will_page_entry_t *entry, uint8_t peer) {
    if (will_txn_peer_pages(space->txn) && (bytes != 4096 || op == WILL_ADDR_MOVE)) return false;
    if (op == WILL_ADDR_ALLOC)
        return entry->state == WILL_PAGE_FREE;
    if (entry->state != WILL_PAGE_ALLOCATED || entry->bytes != bytes)
        return false;
    if (op == WILL_ADDR_MOVE)
        return bytes && entry->owner != peer;
    return op == WILL_ADDR_FREE && (entry->owner == peer || will_txn_peer_pages(space->txn));
}

static void enqueue(will_gaddr_space_t *space, will_node_id_t peer,
                    page_request_t request) {
    page_request_t *record = &space->clients[peer][request.id % GADDR_CALLS];
    *record = request;
    record->arrived = will_wcp_service_now_ms(space->net, space->now);
    record->queued = true;
}

static void dispatch(will_gaddr_space_t *space, uint8_t peer,
                     page_request_t *record, uint64_t elapsed) {
    page_request_t request = *record;
    record->queued = false;
    space->queue_wait += elapsed;
    will_page_entry_t entry;
    will_status_t status = will_gaddr_anchor(space, request.page, &entry);
    if (status != WILL_OK) {
        decide(record, status);
        return;
    }
    if (entry.view != request.view || entry.generation != request.generation ||
        entry.ownership != request.ownership) {
        decide(record, WILL_ERR_STALE);
        return;
    }
    if (!will_txn_page_ready(space->txn, request.page)) {
        decide(record, WILL_ERR_BUSY);
        return;
    }
    if (!allowed(space, request.op, request.bytes, &entry, peer) ||
        request.bytes > space->page_size) {
        decide(record, WILL_ERR_REJECTED);
        return;
    }
    status = link_status((request.staged ? will_txn_staged_request : will_txn_request)(
        space->txn, request.page, request.op == WILL_ADDR_FREE ? 0 : peer,
        request.generation, request.ownership, request.bytes, request.timeout - elapsed, peer, request.id));
    if (status == WILL_OK)
        record->active = true;
    else
        decide(record, status);
}

static will_wcp_status_t send_failure(will_gaddr_space_t *space, uint8_t peer,
                                      const page_request_t *request,
                                      will_status_t error) {
    uint8_t data[RESULT_BYTES] = {0};
    data[5] = 6; /* Unknown failures map to IO, never success. */
    will_write_le(data, request->view, 4);
    data[4] = request->page;
    for (size_t i = 1; i < sizeof(outcomes) / sizeof(outcomes[0]); ++i)
        if (outcomes[i] == error)
            data[5] = i;
    const will_wcp_options_t options = {WILL_WCP_P0, true, request->id};
    return will_wcp_send(space->net, peer, WILL_WCP_ADDR_RESULT, data,
                         sizeof(data), &options, NULL, NULL, NULL);
}

static bool receive_request(will_wcp_t *net, const will_wcp_message_t *msg,
                            void *ctx) {
    will_gaddr_space_t *space = ctx;
    const will_member_view_t *view = will_txn_view(space->txn);
    if (space->local != view->leader.leader_id || msg->length != REQUEST_BYTES || !msg->transaction ||
        !(will_member_bit(msg->peer) & view->roster) ||
        !will_txn_page_valid(msg->data[10]) || (msg->data[11] > WILL_ADDR_MOVE &&
         msg->data[11] != (STAGED | WILL_ADDR_MOVE)))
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
        .op = msg->data[11] & ~STAGED,
        .staged = (msg->data[11] & STAGED) != 0,
        .bytes = will_read_le(msg->data + 12, 4),
        .ownership = will_read_le(msg->data + 16, 4),
    };
    if (!request.timeout)
        return false;
    page_request_t *record = &space->clients[msg->peer][request.id % GADDR_CALLS];
    if (record->source_epoch == node.epoch && request.id <= record->id) {
        if (request.id != record->id || request.timeout != record->timeout || request.view != record->view ||
            request.page != record->page || request.op != record->op ||
            request.bytes != record->bytes || request.staged != record->staged ||
            request.ownership != record->ownership ||
            request.generation != record->generation)
            return false;
        if (!record->queued && !record->active && record->result != WILL_OK)
            record->reply = true;
        return true;
    }
    if (record->active || record->queued || record->reply ||
        request.view != view->version) {
        will_status_t rc = request.view != view->version ? WILL_ERR_STALE : WILL_ERR_BUSY;
        if (send_failure(space, msg->peer, &request, rc) != WILL_WCP_OK)
            return false;
        will_wcp_response_queued(net);
        return true;
    }
    enqueue(space, msg->peer, request);
    return true;
}

static bool receive_result(will_wcp_t *net, const will_wcp_message_t *msg,
                           void *ctx) {
    will_gaddr_space_t *space = ctx;
    if (msg->peer != will_txn_view(space->txn)->leader.leader_id || msg->length != RESULT_BYTES || !msg->data[5] ||
        msg->data[5] >= sizeof(outcomes) / sizeof(outcomes[0]))
        return false;
    gaddr_call_t *call = &space->calls[msg->transaction % GADDR_CALLS];
    const page_request_t *pending = &call->pending;
    if (call->done && !call->completed && !call->send_pending &&
        will_wcp_service_now_ms(net, space->now) < call->deadline &&
        msg->transaction == pending->id &&
        will_read_le(msg->data, 4) == pending->view &&
        msg->data[4] == pending->page) {
        will_wcp_confirm(net, call->ticket);
        complete(call, outcomes[msg->data[5]]);
    }
    return true;
}

bool gaddr_register(will_gaddr_space_t *space) {
    if (!will_wcp_register(space->net, WILL_WCP_ADDR_REQ, receive_request, space))
        return false;
    if (will_wcp_register(space->net, WILL_WCP_ADDR_RESULT, receive_result, space))
        return true;
    will_wcp_register(space->net, WILL_WCP_ADDR_REQ, NULL, NULL);
    return false;
}

static void poll_master(will_gaddr_space_t *space,
                        const will_member_view_t *view) {
    uint64_t now = will_wcp_service_now_ms(space->net, space->now);
    uint8_t start = space->cursor;
    enum { REQUESTS = WILL_WCP_MAX_NODES * GADDR_CALLS };
    for (unsigned i = 0; i < REQUESTS; ++i) {
        unsigned slot = (start + i) % REQUESTS;
        unsigned lane = slot / WILL_WCP_MAX_NODES;
        uint8_t peer = slot % WILL_WCP_MAX_NODES + 1;
        page_request_t *r = &space->clients[peer][lane];
        if (r->active && will_txn_page_state(space->txn, r->page) != WILL_TXN_PREPARING) {
            r->active = false;
            if (!will_txn_committed(space->txn, peer, r->id, r->page, r->view))
                decide(r, r->view == view->version ? WILL_ERR_REJECTED : WILL_ERR_STALE);
        }
        if (!r->queued)
            continue;
        uint64_t elapsed = now - r->arrived;
        if (r->view != view->version || r->source_epoch != view->epoch[peer])
            decide(r, WILL_ERR_STALE);
        else if (elapsed >= r->timeout)
            decide(r, WILL_ERR_TIMEOUT);
        else if (!(will_txn_participants(space->txn) & will_member_bit(peer)))
            decide(r, WILL_ERR_OFFLINE);
        else if (will_txn_page_ready(space->txn, r->page)) {
            space->cursor = (slot + 1) % REQUESTS;
            dispatch(space, peer, r, elapsed);
        }
    }
    for (unsigned lane = 0; lane < GADDR_CALLS; ++lane) {
        for (will_node_id_t peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer) {
            page_request_t *request = &space->clients[peer][lane];
            gaddr_call_t *call = &space->calls[lane];
            if (!request->reply)
                continue;
            if (peer == space->local) {
                if (call->done && call->pending.id == request->id)
                    complete(call, request->result);
                request->reply = false;
                continue;
            }
            if (view->epoch[peer] != request->source_epoch) {
                request->reply = false;
                continue;
            }
            if (retry_due(space, request) > now)
                continue;
            will_wcp_status_t status = send_failure(space, peer, request, request->result);
            if (status != WILL_WCP_BUSY)
                request->reply = false;
            else
                defer(space, request, now);
        }
    }
}

void will_gaddr_poll(will_gaddr_space_t *space, uint64_t now) {
    if (!space || now < space->now)
        return;
    space->now = now;
    now = will_wcp_service_now_ms(space->net, now);
    const will_member_view_t *view = will_txn_view(space->txn);
    if (space->local == view->leader.leader_id)
        poll_master(space, view);
    else if (space->was_leader)
        memset(space->clients, 0, sizeof(space->clients));
    space->was_leader = space->local == view->leader.leader_id;
    for (unsigned lane = 0; lane < GADDR_CALLS; ++lane) {
        gaddr_call_t *call = &space->calls[lane];
        if (!call->done)
            continue;
        if (!will_txn_view_ready(space->txn))
            complete(call, WILL_ERR_OFFLINE);
        else if (view->version != call->pending.view ||
                 view->epoch[view->leader.leader_id] != call->requested_master_epoch)
            complete(call, WILL_ERR_STALE);
        else if (!call->completed && now >= call->deadline)
            complete(call, WILL_ERR_TIMEOUT);
        else if (!call->completed && call->send_pending) {
            if (retry_due(space, &call->pending) <= now) {
                will_status_t status = send_request(space, call, now);
                if (status == WILL_ERR_BUSY)
                    defer(space, &call->pending, now);
                else {
                    call->send_pending = false;
                    if (status != WILL_OK)
                        complete(call, status);
                }
            }
        } else if (!call->completed && will_txn_committed(space->txn, space->local,
                     call->pending.id, call->pending.page, call->pending.view)) {
            const page_request_t *r = &call->pending;
            will_resource_t entry;
            bool released = r->op == WILL_ADDR_FREE;
            uint32_t generation = r->generation + (r->op != WILL_ADDR_MOVE);
            uint32_t ownership = released || !r->bytes ? 0 : r->ownership + 1;
            if (!will_txn_get(space->txn, r->page, &entry) ||
                entry.owner != (released ? 0 : space->local) ||
                entry.bytes != (released ? 0 : r->bytes) ||
                entry.generation != generation || entry.ownership != ownership)
                complete(call, WILL_ERR_STALE);
            else if (entry.bytes && space->published &&
                     !space->published(space->publisher, r->page, entry))
                complete(call, WILL_ERR_NOT_FOUND);
            else
                complete(call, WILL_OK);
        }
        if (call->completed) {
            /* A blocked transport may still hold an unsent request. */
            will_wcp_cancel(space->net, call->ticket);
            call->ticket = 0;
            will_gaddr_done_t done = call->done;
            call->done = NULL;
            call->completed = false;
            call->send_pending = false;
            if (call->pending.staged && space->discard)
                space->discard(space->publisher, call->pending.page);
            done(call->pending.result, call->pending.page, call->done_ctx);
        }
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
        !will_txn_page_valid(page))
        return WILL_ERR_INVALID;
    uint64_t now = will_wcp_service_now_ms(space->net, space->now);
    if (UINT64_MAX - now < timeout)
        return WILL_ERR_INVALID;
    uint64_t deadline = now + timeout;
    uint32_t id = space->next_id;
    for (unsigned i = 0; i < GADDR_CALLS; ++i)
        if (space->calls[i].done && space->calls[i].pending.page == page)
            return WILL_ERR_BUSY;
    gaddr_call_t *call = NULL;
    for (unsigned i = 0; i < GADDR_CALLS && id < UINT32_MAX; ++i) {
        unsigned lane = ++id % GADDR_CALLS;
        page_request_t *r = &space->clients[space->local][lane];
        if (!space->calls[lane].done && !r->queued && !r->active && !r->reply) {
            call = &space->calls[lane];
            break;
        }
    }
    if (!call)
        return WILL_ERR_BUSY;
    will_page_entry_t entry;
    will_status_t status = will_gaddr_anchor(space, page, &entry);
    if (status != WILL_OK)
        return status;
    if (entry.leader.term != expected->leader.term ||
        entry.leader.leader_id != expected->leader.leader_id ||
        entry.master_epoch != expected->master_epoch ||
        entry.view != expected->view ||
        entry.generation != expected->generation ||
        entry.ownership != expected->ownership)
        return WILL_ERR_STALE;
    if (!allowed(space, op, bytes, &entry, space->local))
        return WILL_ERR_REJECTED;
    page_request_t request = {
        .source_epoch = will_wcp_epoch(space->net),
        .id = id,
        .view = entry.view,
        .generation = entry.generation,
        .page = page,
        .op = op,
        .bytes = bytes,
        .ownership = entry.ownership,
        .timeout = timeout,
    };
    if (op == WILL_ADDR_MOVE && entry.owner == entry.leader.leader_id &&
        space->reserve && space->discard && space->reserve(space->publisher, page))
        request.staged = true;
    space->next_id = id;
    *call = (gaddr_call_t){.pending = request, .deadline = deadline,
                          .requested_master_epoch = expected->master_epoch};
    if (space->local == will_txn_view(space->txn)->leader.leader_id) {
        enqueue(space, space->local, request);
    } else {
        status = send_request(space, call, now);
        if (status == WILL_ERR_BUSY) {
            call->send_pending = true;
            defer(space, &call->pending, now);
        } else if (status != WILL_OK) {
            if (request.staged)
                space->discard(space->publisher, page);
            return status;
        }
    }
    call->done = done;
    call->done_ctx = ctx;
    return WILL_OK;
}

bool will_gaddr_local_pending(const will_gaddr_space_t *space, will_page_id_t page) {
    if (space)
        for (unsigned i = 0; i < GADDR_CALLS; ++i)
            if (space->calls[i].done && space->calls[i].pending.page == page)
                return true;
    return false;
}

void will_gaddr_publication_check(will_gaddr_space_t *space,
    bool (*check)(void *, uint8_t, will_resource_t), void *ctx) {
    space->published = check;
    space->publisher = ctx;
}
void will_gaddr_staging(will_gaddr_space_t *s, bool (*reserve)(void *, uint8_t),
                        void (*discard)(void *, uint8_t)) {
    s->reserve = reserve;
    s->discard = discard;
}

bool will_gaddr_staged(const will_gaddr_space_t *s, const uint8_t *p) {
    uint32_t id = will_read_le(p + 23, 4);
    const gaddr_call_t *call = &s->calls[id % GADDR_CALLS];
    const page_request_t *r = &call->pending;
    const will_member_view_t *v = will_txn_view(s->txn);
    return call->done && !call->completed && !call->send_pending && r->staged &&
           will_wcp_service_now_ms(s->net, s->now) < call->deadline &&
           call->requested_master_epoch == v->epoch[v->leader.leader_id] &&
           r->id == id && r->view == will_read_le(p, 4) && r->view == v->version &&
           r->page == p[8] && p[9] == s->local && p[22] == s->local &&
           r->generation == will_read_le(p + 4, 4) &&
           r->ownership == will_read_le(p + 10, 4) && r->bytes == will_read_le(p + 14, 4);
}

uint64_t will_gaddr_queue_wait(const will_gaddr_space_t *space) {
    return space->queue_wait;
}

uint64_t will_gaddr_deadline_ms(const will_gaddr_space_t *s) {
    uint64_t next = UINT64_MAX;
    for (unsigned i = 0; i < GADDR_CALLS; ++i) {
        const gaddr_call_t *call = &s->calls[i];
        if (call->completed)
            return s->now;
        if (call->done && call->deadline < next)
            next = call->deadline;
        if (call->done && call->send_pending && retry_due(s, &call->pending) < next)
            next = retry_due(s, &call->pending);
        for (unsigned peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer) {
            const page_request_t *r = &s->clients[peer][i];
            if (r->reply && retry_due(s, r) < next)
                next = retry_due(s, r);
            if ((r->queued && will_txn_page_ready(s->txn, r->page)) ||
                (r->active && will_txn_page_state(s->txn, r->page) != WILL_TXN_PREPARING))
                return s->now;
            if (r->queued && r->arrived + r->timeout < next)
                next = r->arrived + r->timeout;
        }
    }
    return next;
}
