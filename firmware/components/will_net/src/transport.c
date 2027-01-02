#include "willos/short_trace.h"
#include "willos/flow_trace.h"
#include "net_internal.h"
#ifdef WILL_WCP_EXTERNAL_BULK
#include "esp_heap_caps.h"
#endif

will_wcp_t *will_wcp_create(const will_wcp_config_t *c) {
    if (!c || !c->local_id || c->local_id > WILL_WCP_MAX_NODES || !c->epoch ||
        c->peer_count > WILL_WCP_MAX_NODES - 1 ||
        (unsigned)c->role > WILL_WCP_ROLE_COORDINATOR || !c->transport.open ||
        c->compact_feedback_grace_ms > 50 ||
        c->multifrag_policy > WILL_WCP_MULTIFRAG_BIDI ||
        (c->multifrag_policy && !c->multi_fragment) ||
        (c->credit_wait && (!c->transport.can_send_lane || !c->transport.credit_waiting)) ||
        !c->transport.close || !c->transport.send ||
        (c->secure && !c->transport.hmac) ||
        (c->time_sync_policy != WILL_TIME_SYNC_LEGACY &&
         c->time_sync_policy != WILL_TIME_SYNC_CONSUMER_ONLY) ||
        c->time_reference > WILL_WCP_MAX_NODES ||
        c->slot_count > WILL_WCP_MAX_NODES ||
        (c->timeslots && (!c->time_reference ||
                          (c->slot_count && c->slot_count < c->local_id))))
        return NULL;
#ifdef WILL_WCP_EXTERNAL_BULK
    will_wcp_t *w = heap_caps_calloc(1, sizeof(*w), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (w) {
        w->bulk = heap_caps_calloc(1, sizeof(*w->bulk), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!w->bulk) { free(w); return NULL; }
        w->tx = w->bulk->tx;
        w->payload = w->bulk->payload;
        w->rx = w->bulk->rx;
    }
#else
    will_wcp_t *w = calloc(1, sizeof(*w));
#endif
    if (!w)
        return NULL;
    w->config = net_config_from_public(c);
    w->taken_ack_enabled = c->p2p_taken_ack;
    w->multifrag_enabled = c->multi_fragment;
    w->multifrag_policy = c->multifrag_policy;
    w->control_mux_enabled = c->control_mux;
    w->control_bundle_enabled = c->control_bundle;
    w->credit_wait = c->credit_wait;
    if (!w->config.heartbeat_ms)
        w->config.heartbeat_ms = 1000;
    if (!w->config.retry_ms)
        w->config.retry_ms = 60;
    w->adaptive = !c->retry_ms;
    if (!w->config.slot_ms)
        w->config.slot_ms = 20;
    if (!w->config.slot_count)
        w->config.slot_count = WILL_WCP_MAX_NODES;
    for (size_t i = 0; i < c->peer_count; ++i) {
        const will_wcp_peer_t *p = &c->peers[i];
        const uint8_t zero[16] = {0};
        if (!p->id || p->id > WILL_WCP_MAX_NODES || p->id == c->local_id ||
            w->peers[p->id].config.id || (p->mac[0] & 1) ||
            !memcmp(p->mac, zero, 6) || p->encrypted != c->secure ||
            (unsigned)p->role > WILL_WCP_ROLE_COORDINATOR ||
            (c->secure && !memcmp(p->lmk, zero, 16)))
            goto invalid;
        for (size_t j = 0; j < i; ++j)
            if (!memcmp(p->mac, c->peers[j].mac, 6) ||
                (c->secure && !memcmp(p->lmk, c->peers[j].lmk, 16)))
                goto invalid;
        w->peers[p->id].config = net_peer_identity(p);
        w->peers[p->id].status.role = p->role;
        static const uint8_t label[] = "WillOS WCP v1 auth";
        if (c->secure &&
            !c->transport.hmac(c->transport.ctx, p->lmk, sizeof(p->lmk), label,
                               sizeof(label) - 1, w->peers[p->id].key))
            goto invalid;
    }
    if (c->time_reference && c->time_reference != c->local_id &&
        !w->peers[c->time_reference].config.id)
        goto invalid;
    return w;
invalid:
#ifdef WILL_WCP_EXTERNAL_BULK
    free(w->bulk);
#endif
    free(w);
    return NULL;
}

will_wcp_status_t will_wcp_start(will_wcp_t *w) {
    if (!w || w->running || w->started_before)
        return WILL_WCP_INVALID;
    size_t limit = 0;
    will_wcp_status_t status =
        w->config.transport.open(w->config.transport.ctx, &limit);
    if (status != WILL_WCP_OK)
        return status;
    size_t requested = w->config.frame_limit ? w->config.frame_limit : WILL_WCP_MAX_FRAME;
    w->frame_limit = limit < requested ? limit : requested;
    if (w->frame_limit > WILL_WCP_MAX_FRAME)
        w->frame_limit = WILL_WCP_MAX_FRAME;
    if (w->frame_limit < WILL_WCP_HEADER + WILL_WCP_TAG + 128) {
        w->config.transport.close(w->config.transport.ctx);
        return WILL_WCP_INVALID;
    }
    memset(w->credit_blocked,0,sizeof(w->credit_blocked));
    w->running = w->started_before = true;
    return WILL_WCP_OK;
}

void will_wcp_stop(will_wcp_t *w) {
    if (!w || !w->running || w->stopping)
        return;
    w->stopping = true;
    will_wcp_set_data_headroom(w,false);
    memset(w->credit_blocked,0,sizeof(w->credit_blocked));
    for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        peer_t *p = &w->peers[id];
        if (p->status.online)
            net_control(w, id, WILL_WCP_LEAVE, p->status.epoch, 0, NULL, 0);
    }
    while (net_send_control(w) == NET_SEND_PROGRESS)
        ;
    w->running = false;
    w->config.transport.close(w->config.transport.ctx);
    for (unsigned i = 0; i < TX_SLOTS; ++i)
        if (w->tx[i].dst)
            net_finish(w, &w->tx[i], WILL_WCP_CANCELLED);
    for (unsigned i = 0; i < RX_SLOTS; ++i)
        if (w->rx[i].header.src)
            net_release(w, &w->rx[i]);
    for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        w->peers[id].status.online = w->peers[id].status.clock_valid = false;
}

void will_wcp_destroy(will_wcp_t *w) {
    will_wcp_stop(w);
#ifdef WILL_WCP_EXTERNAL_BULK
    if (w) free(w->bulk);
#endif
    free(w);
}

bool will_wcp_register(will_wcp_t *w, will_wcp_type_t type,
                       will_wcp_handler_t fn, void *ctx) {
    if (!w || type < WILL_WCP_STATUS || type == 28 || type == 29 || type >= WILL_WCP_TYPE_COUNT ||
        (fn && w->handlers[type].fn))
        return false;
    w->handlers[type].fn = fn;
    w->handlers[type].ctx = ctx;
    return true;
}

will_wcp_status_t will_wcp_send(will_wcp_t *w, uint8_t dst,
                                will_wcp_type_t type, const void *data,
                                size_t length,
                                const will_wcp_options_t *options,
                                will_wcp_complete_t done, void *ctx,
                                uint32_t *ticket) {
    return will_wcp_send_prefixed(w, dst, type, NULL, 0, data, length, options,
                                  done, ctx, ticket);
}

will_wcp_status_t
will_wcp_send_prefixed(will_wcp_t *w, uint8_t dst, will_wcp_type_t type,
                       const void *prefix, size_t prefix_size, const void *data,
                       size_t data_size, const will_wcp_options_t *options,
                       will_wcp_complete_t done, void *ctx, uint32_t *ticket) {
    return will_wcp_send_prefixed_until(w, dst, type, prefix, prefix_size, data,
                                       data_size, options, 0, done, ctx, ticket);
}

will_wcp_status_t
will_wcp_send_prefixed_until(will_wcp_t *w, uint8_t dst, will_wcp_type_t type,
                             const void *prefix, size_t prefix_size,
                             const void *data, size_t data_size,
                             const will_wcp_options_t *options, uint64_t expires,
                             will_wcp_complete_t done, void *ctx, uint32_t *ticket) {
    if ((!prefix && prefix_size) || (!data && data_size) ||
        prefix_size > WILL_WCP_MAX_MESSAGE ||
        data_size > WILL_WCP_MAX_MESSAGE - prefix_size)
        return WILL_WCP_INVALID;
    will_wcp_reservation_t handle;
    uint8_t *copy;
    will_wcp_status_t result = will_wcp_tx_reserve(w, dst, type,
        prefix_size + data_size, options, expires, &handle, &copy);
    if (result != WILL_WCP_OK)
        return result;
    if (prefix_size)
        memcpy(copy, prefix, prefix_size);
    if (data_size)
        memcpy(copy + prefix_size, data, data_size);
    result = will_wcp_tx_submit(handle, done, ctx, ticket);
    if (result != WILL_WCP_OK)
        will_wcp_tx_release(handle);
    return result;
}

bool will_wcp_peer_limits(const will_wcp_t *w, uint8_t peer,
                          will_wcp_peer_limits_t *out) {
    if (!w || !out || !peer || peer > WILL_WCP_MAX_NODES ||
        !w->running || !w->peers[peer].status.online)
        return false;
    const will_wcp_node_status_t *p = &w->peers[peer].status;
    unsigned single = p->frame_limit - (w->config.secure ? WILL_WCP_TAG : 0)
                      - (p->compact ? WILL_WCP_SHORT_HEADER : WILL_WCP_HEADER);
    unsigned stride = single - (p->compact ? 4 : 0);
    *out = (will_wcp_peer_limits_t){
        .frame_limit = p->frame_limit, .single_payload = single,
        .payload_stride = stride, .secure = w->config.secure, .compact = p->compact,
        .fragment_window = p->compact ? 6 : WINDOW,
        .max_message = stride * 64 < WILL_WCP_MAX_MESSAGE ? stride * 64 : WILL_WCP_MAX_MESSAGE};
    return true;
}

will_wcp_status_t will_wcp_tx_reserve(will_wcp_t *w, uint8_t dst,
    will_wcp_type_t type, size_t length, const will_wcp_options_t *options,
    uint64_t expires, will_wcp_reservation_t *handle, uint8_t **out) {
    if (!w || !w->running || w->stopping || !dst || dst > WILL_WCP_MAX_NODES ||
        type < WILL_WCP_STATUS || type == 28 || type == 29 || type >= WILL_WCP_TYPE_COUNT ||
        !handle || !out || length > WILL_WCP_MAX_MESSAGE)
        return WILL_WCP_INVALID;
    if (!w->config.secure && type >= WILL_WCP_PAGE_REQ &&
        (type <= WILL_WCP_TASK_RESULT || type >= WILL_WCP_VIEW))
        return WILL_WCP_REJECTED;
    if (!w->peers[dst].status.online)
        return WILL_WCP_OFFLINE;
    will_wcp_options_t o = {.priority = WILL_WCP_P1, .reliable = true};
    if (type == WILL_WCP_PAGE_DATA)
        o.priority = WILL_WCP_P2;
    else if (type == WILL_WCP_STATUS || type == WILL_WCP_PAGE_COMMIT)
        o.priority = WILL_WCP_P0;
    if (options)
        o = *options;
    if ((unsigned)o.priority > WILL_WCP_P2)
        return WILL_WCP_INVALID;
    will_wcp_peer_limits_t limits;
    if (!will_wcp_peer_limits(w, dst, &limits))
        return WILL_WCP_OFFLINE;
    if (expires && expires <= w->now)
        return WILL_WCP_TIMEOUT;
    size_t stride = limits.payload_stride;
    size_t count = length > limits.single_payload ? (length + stride - 1) / stride : 1;
    if (count > 64 || (count > 1 && !o.reliable))
        return WILL_WCP_INVALID;
    if (w->next_ticket == UINT32_MAX || w->stats.queue_depth[o.priority] >= 8 ||
        (length > 256 && w->large >= (o.priority == WILL_WCP_P0 ? 4u : 3u))) {
        ++w->stats.queue_dropped[o.priority];
        return WILL_WCP_BUSY;
    }
    tx_t *tx = w->tx;
    while (tx->dst)
        ++tx;
    uint8_t *copy = tx->local;
    if (length > sizeof(tx->local)) {
        unsigned slot = 0;
        while (slot < 4 && w->occupied[slot])
            ++slot;
        if (slot == 4)
            return WILL_WCP_BUSY;
        w->occupied[slot] = true;
        copy = w->payload[slot];
    }
    *tx = (tx_t){.dst = dst,
                 .type = type,
                 .priority = o.priority,
                 .reliable = o.reliable,
                 .ticket = ++w->next_ticket,
                 .transaction = o.transaction,
                 .count = count,
                 .stride = count > 1 ? stride : 0,
                 .length = length,
                 .data = copy,
                 .reserved = true,
                 .expires = expires,
                 .enqueued = w->now};
    *handle = (will_wcp_reservation_t){w, tx->ticket};
    *out = copy;
    if (length > 256)
        ++w->large;
    uint32_t depth = ++w->stats.queue_depth[o.priority];
    if (depth > w->stats.queue_peak[o.priority])
        w->stats.queue_peak[o.priority] = depth;
    return WILL_WCP_OK;
}

static tx_t *reserved_tx(will_wcp_reservation_t h) {
    if (h.instance && h.token)
        for (unsigned i = 0; i < TX_SLOTS; ++i) {
            tx_t *tx = &h.instance->tx[i];
            if (tx->reserved && tx->ticket == h.token)
                return tx;
        }
    return NULL;
}

will_wcp_status_t will_wcp_tx_submit(will_wcp_reservation_t h,
    will_wcp_complete_t done, void *ctx, uint32_t *ticket) {
    tx_t *tx = reserved_tx(h);
    if (!tx)
        return WILL_WCP_INVALID;
    if (tx->expires && tx->expires <= h.instance->now)
        return WILL_WCP_TIMEOUT;
    tx->reserved = false;
    tx->done = done;
    tx->ctx = ctx;
    if (ticket)
        *ticket = tx->ticket;
    WST(WST_Q,tx->type,tx->transaction,tx->ticket);
    WFT_EVENT(WFT_TX_QUEUE,tx->type,tx->dst,tx->priority,tx->transaction,tx->ticket,tx->length);
#ifdef WILL_SHORT_TRACE
    if(tx->length<=128&&(tx->type==WILL_WCP_MEM_FETCH_RESULT||tx->type==WILL_WCP_ECHO_REPLY||tx->type==WILL_WCP_SYNC_RESULT))
        will_st_queue_short();
#endif
    return WILL_WCP_OK;
}

void will_wcp_tx_release(will_wcp_reservation_t h) {
    tx_t *tx = reserved_tx(h);
    if (tx)
        net_finish(h.instance, tx, WILL_WCP_CANCELLED);
}

void will_wcp_response_queued(will_wcp_t *w) {
    w->implicit_ack = true;
}

bool will_wcp_peer_p2p_ack(const will_wcp_t *w, uint8_t peer) {
    return w && peer && peer <= WILL_WCP_MAX_NODES && w->config.secure &&
        w->peers[peer].status.online && w->peers[peer].status.compact && w->peers[peer].p2p_ack;
}

bool will_wcp_peer_multifrag(const will_wcp_t *w, uint8_t peer) {
    return w && peer && peer <= WILL_WCP_MAX_NODES && w->config.secure &&
        w->peers[peer].status.online && w->peers[peer].status.compact &&
        w->peers[peer].multi_fragment;
}

static bool multifrag_idle(const will_wcp_t *w) {
    for (unsigned i = 0; i < TX_SLOTS; ++i)
        if (w->tx[i].dst && w->tx[i].count > 1) return false;
    return true;
}

static void multifrag_clear_pressure(will_wcp_t *w) {
    for (unsigned i = 1; i <= WILL_WCP_MAX_NODES; ++i)
        w->peers[i].multifrag_backoff = 0;
}

bool will_wcp_set_multi_fragment(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && !w->config.multi_fragment)) return false;
    if (w->multifrag_enabled == enabled) return true;
    if (!multifrag_idle(w)) return false;
    w->multifrag_enabled = enabled;
    multifrag_clear_pressure(w);
    return true;
}

bool will_wcp_set_multifrag_policy(will_wcp_t *w, will_wcp_multifrag_policy_t policy) {
    if (!w || (unsigned)policy > WILL_WCP_MULTIFRAG_BIDI ||
        (policy != WILL_WCP_MULTIFRAG_INTERLEAVE && !w->config.multi_fragment)) return false;
    if (w->multifrag_policy == policy) return true;
    if (!multifrag_idle(w)) return false;
    w->multifrag_policy = (uint8_t)policy;
    multifrag_clear_pressure(w);
    return true;
}

uint8_t will_wcp_multifrag_backoff(const will_wcp_t *w, uint8_t peer) {
    return will_wcp_peer_multifrag(w,peer) ? w->peers[peer].multifrag_backoff : 0;
}

void will_wcp_set_taken_ack(will_wcp_t *w, bool enabled) {
    if (w) w->taken_ack_enabled = enabled && w->config.p2p_taken_ack;
}

bool will_wcp_peer_taken_ack(const will_wcp_t *w, uint8_t peer) {
    return will_wcp_peer_p2p_ack(w,peer) && w->config.p2p_taken_ack &&
           w->peers[peer].p2p_taken_ack;
}

bool will_wcp_taken_ack_enabled(const will_wcp_t *w, uint8_t peer) {
    return will_wcp_peer_taken_ack(w,peer) && w->taken_ack_enabled;
}

void will_wcp_taken_submitted(will_wcp_t *w) {
    if (w) w->taken_submitted = true;
}

bool will_wcp_retire_taken(will_wcp_t *w, uint32_t ticket,
                            const will_wcp_message_t *receipt) {
    if (!w || !w->config.secure || !receipt || receipt->type!=WILL_WCP_P2P_TAKEN ||
        receipt->length!=WILL_WCP_P2P_KEY_BYTES || !receipt->data ||
        !ticket || !receipt->peer || receipt->peer>WILL_WCP_MAX_NODES ||
        !w->peers[receipt->peer].status.online) return false;
    for (unsigned i=0;i<TX_SLOTS;++i) {
        tx_t *tx = &w->tx[i];
        if (tx->ticket!=ticket || tx->dst!=receipt->peer ||
            tx->transaction!=receipt->transaction || !tx->reliable || tx->reserved) continue;
        bool transfer=tx->type==WILL_WCP_P2P_TRANSFER &&
            tx->length==WILL_WCP_P2P_TRANSFER_BYTES && tx->count>1;
        bool query=tx->type==WILL_WCP_P2P_TAKEN_QUERY &&
            tx->length==WILL_WCP_P2P_KEY_BYTES && tx->count==1;
        if ((!transfer&&!query) || memcmp(tx->data,receipt->data,WILL_WCP_P2P_KEY_BYTES)) return false;
        /* The TAKEN proves custody, not that a later transmission completed:
         * cancel an exact redundant, partial retransmission rather than
         * reporting an unsent frame as delivered. */
        if (tx->sequence && tx->sent==full(tx->count)) {
            if (transfer && will_wcp_peer_taken_ack(w,receipt->peer))
                ++w->stats.p2p_taken_ack_rx;
            net_finish(w,tx,WILL_WCP_OK);
        } else net_finish(w,tx,WILL_WCP_CANCELLED);
        return true;
    }
    return false;
}

bool will_wcp_ticket_pending(const will_wcp_t *w, uint32_t ticket) {
    if (!w || !ticket) return false;
    for (unsigned i=0;i<TX_SLOTS;++i)
        if (w->tx[i].dst && w->tx[i].ticket == ticket) return true;
    return false;
}

bool will_wcp_confirm(will_wcp_t *w, uint32_t ticket) {
    if (!w || !ticket)
        return false;
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        tx_t *tx = &w->tx[i];
        if (tx->ticket == ticket && tx->dst && tx->sent == full(tx->count)) {
            net_finish(w, tx, WILL_WCP_OK);
            return true;
        }
    }
    return false;
}

bool will_wcp_cancel(will_wcp_t *w, uint32_t ticket) {
    if (!w || !ticket)
        return false;
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        tx_t *tx = &w->tx[i];
        if (tx->dst && tx->ticket == ticket) {
            net_finish(w, tx, WILL_WCP_CANCELLED);
            return true;
        }
    }
    return false;
}

bool net_tx_expired(const will_wcp_t *w, const tx_t *tx, uint64_t now) {
    uint64_t ttl = ((uint64_t)w->config.retry_ms * 32 +
        (uint64_t)w->config.slot_count * w->config.slot_ms * 16) * 16;
    return (now >= tx->enqueued && now - tx->enqueued >= ttl) ||
        (tx->expires && now >= tx->expires) ||
        (w->adaptive && tx->sequence && now >= tx->first_sent &&
         now - tx->first_sent >= 1500);
}

void net_expire_tx(will_wcp_t *w) {
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        tx_t *tx = &w->tx[i];
        if (tx->dst && net_tx_expired(w, tx, w->now))
            net_finish(w, tx, WILL_WCP_TIMEOUT);
    }
}

void net_refresh_tx(will_wcp_t *w) {
    if (!w->config.transport.deadline_now_ms) return;
    uint64_t now = w->config.transport.deadline_now_ms(w->config.transport.ctx);
    if (now <= w->now) return;
    w->now = now;
    net_expire_tx(w);
}

void will_wcp_advance(will_wcp_t *w, uint64_t now) {
    if (!w || !w->running || now < w->now)
        return;
    w->now = now;
    net_expire_tx(w);
    uint64_t interval = w->config.heartbeat_ms;
    uint64_t assembly_ttl =
        (uint64_t)w->config.retry_ms * 32 +
        (uint64_t)w->config.slot_count * w->config.slot_ms * 16;
    for (unsigned i = 0; i < RX_SLOTS; ++i) {
        assembly_t *a = &w->rx[i];
        if (a->header.src && a->report_due && now >= a->report_due) {
            net_respond(w, &a->header, WILL_WCP_WINDOW, a->received);
            a->report_due = 0;
        }
        if (a->header.src && now - a->updated >= assembly_ttl) {
            net_record(&w->peers[a->header.src].replay[a->header.flags & 3],
                       a->header.sequence, false);
            net_release(w, a);
            ++w->stats.reassembly_expired;
        }
    }
    net_probe(w, now, interval);
}

bool will_wcp_set_rx_ready_hook(will_wcp_t *w,bool (*pending)(void *),
                                void (*notify)(void *),void *ctx){
    if(!w || (!!pending != !!notify) || (pending && !ctx))return false;
    if(w->rx_ready_pending && pending && w->rx_ready_ctx!=ctx)return false;
    w->rx_ready_pending=pending;w->rx_ready_notify=notify;w->rx_ready_ctx=ctx;
    return true;
}

void will_wcp_poll(will_wcp_t *w, uint64_t now) {
    if (!w || !w->running || now < w->now)
        return;
    will_wcp_advance(w, now);
    will_wcp_flush(w);
}

uint64_t will_wcp_now_ms(const will_wcp_t *w) { return w ? w->now : 0; }

void will_wcp_link_stats(will_wcp_t *w, uint32_t ok, uint32_t failed,
                         uint32_t dropped) {
    w->stats.mac_ok += ok;
    w->stats.mac_failed += failed;
    w->stats.rx_dropped += dropped;
}

bool will_wcp_node_status(const will_wcp_t *w, uint8_t id,
                          will_wcp_node_status_t *out) {
    if (!w || !out || !id || id > WILL_WCP_MAX_NODES || !w->peers[id].config.id)
        return false;
    *out = w->peers[id].status;
    return true;
}

size_t will_wcp_frame_limit(const will_wcp_t *w) {
    return w && w->running ? w->frame_limit : 0;
}

static int compare_sample(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

void will_wcp_stats(const will_wcp_t *w, will_wcp_stats_t *out) {
    if (!w || !out)
        return;
    *out = w->stats;
    uint32_t samples[128];
    size_t count = w->stats.rtt_count < 128 ? (size_t)w->stats.rtt_count : 128;
    if (count) {
        memcpy(samples, w->rtt, count * sizeof(*samples));
        qsort(samples, count, sizeof(*samples), compare_sample);
        out->rtt_p50_ms = samples[(count * 50 + 99) / 100 - 1];
        out->rtt_p95_ms = samples[(count * 95 + 99) / 100 - 1];
        out->rtt_p99_ms = samples[(count * 99 + 99) / 100 - 1];
    }
}

bool will_wcp_trace_attach(will_wcp_t *w, will_wcp_trace_t *trace) {
    if (!w) return false;
    w->trace = trace;
    if (trace) {
        trace->control_stamp_valid = 0;
        memset(trace->retry_event_ticket,0,sizeof(trace->retry_event_ticket));
    }
    return true;
}

bool will_wcp_set_time_sync(will_wcp_t *w, will_time_sync_policy_t policy, bool consumer) {
    if (!w || (policy != WILL_TIME_SYNC_LEGACY && policy != WILL_TIME_SYNC_CONSUMER_ONLY))
        return false;
    w->config.time_sync_policy = policy;
    w->config.clock_consumer = consumer;
    return true;
}

bool will_wcp_set_bulk_rto_floor(will_wcp_t *w, uint16_t ms) {
    if (!w || (ms && (ms < 20 || ms > 100))) return false;
    w->bulk_rto_floor=ms;
    return true;
}

bool will_wcp_set_multi_rto(will_wcp_t *w, bool enabled) {
    if (!w) return false;
    w->config.multi_rto = enabled;
    return true;
}

uint16_t will_wcp_multi_rto(const will_wcp_t *w, uint8_t peer, unsigned fragments) {
    if (!w || !w->adaptive || !peer || peer > WILL_WCP_MAX_NODES ||
        !w->peers[peer].config.id || fragments < 2 || fragments > 64)
        return 0;
    return net_multi_rto(&w->peers[peer], fragments);
}

bool will_wcp_set_feedback_grace(will_wcp_t *w, uint16_t ms) {
    if (!w || ms > 50) return false;
    w->config.compact_feedback_grace_ms = ms;
    return true;
}

bool will_wcp_set_control_guard(will_wcp_t *w, uint16_t age_ms) {
    if (!w) return false;
    if (w->config.control_guard_ms != age_ms) w->guard_cooldown = 0;
    w->config.control_guard_ms = age_ms;
    return true;
}

bool will_wcp_pressure_sample(const will_wcp_t *w, will_wcp_pressure_t *out) {
    if (!w || !out) return false;
    *out = (will_wcp_pressure_t){.running = w->running && !w->stopping,
        .control_queued = (uint8_t)w->control_count,
        .large_free = (uint8_t)(4 - w->large)};
    for (unsigned i = 0; i < 3; ++i)
        out->lane_depth[i] = (uint8_t)w->stats.queue_depth[i];
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        const tx_t *t = &w->tx[i];
        if (!t->dst) ++out->tx_free;
        else if (!t->reserved && t->priority == WILL_WCP_P0 && !t->sequence &&
                 w->now >= t->enqueued && w->now - t->enqueued > out->oldest_p0_ms)
            out->oldest_p0_ms = w->now - t->enqueued;
    }
    for (unsigned i = 0; i < RX_SLOTS; ++i)
        if (!w->rx[i].header.src) ++out->rx_free;
    return true;
}

uint8_t will_wcp_local_id(const will_wcp_t *w) {
    return w ? w->config.local_id : 0;
}
uint64_t will_wcp_epoch(const will_wcp_t *w) { return w ? w->config.epoch : 0; }
bool will_wcp_secure(const will_wcp_t *w) { return w && w->config.secure; }

uint64_t will_wcp_next_deadline(const will_wcp_t *w) {
    if (!w || !w->running) return 0;
    uint64_t next = UINT64_MAX;
    const bool control_gate=net_credit_gate(w, 0);
    const bool data_gate = net_credit_gate(w, 1) ||
        (control_gate && (w->control_count || w->stats.queue_depth[0]));
    uint64_t ttl = (uint64_t)w->config.retry_ms * 32 +
                   (uint64_t)w->config.slot_count * w->config.slot_ms * 16;
#define EARLIER(t) do { uint64_t due = (t); if (due < next) next = due; } while (0)
    if (!control_gate && w->control_count)
        EARLIER(net_piggy_idle_hold(w) ? w->control[w->control_cursor].hold_until : w->now + 1);
    for (unsigned i=1; i<=WILL_WCP_MAX_NODES; ++i) {
        const peer_t *p=&w->peers[i];
        if (!p->config.id) continue;
        bool page_online = w->page_mode && p->status.online;
        bool sample_clock = w->config.timeslots || w->config.clock_consumer;
        if (!page_online || (sample_clock && i == w->config.time_reference))
            EARLIER(p->next_probe);
        if (p->status.online && !w->page_mode)
            EARLIER(p->status.seen_ms + 3ULL*w->config.heartbeat_ms);
    }
    for (unsigned i=0;i<RX_SLOTS;i++) {
        const assembly_t *a=w->rx+i;
        if (!a->header.src) continue;
        if (a->report_due) EARLIER(a->report_due);
        EARLIER(a->updated+ttl);
    }
    for (unsigned i=0;i<TX_SLOTS;i++) {
        const tx_t *t=w->tx+i;
        if (!t->dst) continue;
        EARLIER(t->enqueued+ttl*16);
        if (t->expires) EARLIER(t->expires);
        if (t->reserved) continue;
        if(w->adaptive && t->sequence) EARLIER(t->first_sent+1500);
        if(t->busy_until>w->now) {
            EARLIER(t->busy_until);
            continue;
        }
        bool credit_gate = t->priority ? data_gate : control_gate;
        unsigned inflight=0;
        for(unsigned f=0; f<t->count; ++f) {
            if(!(t->sent & bit(f)) || (t->acknowledged & bit(f))) continue;
            inflight++;
            if (!credit_gate || t->deadline[f]>w->now) EARLIER(t->deadline[f]);
        }
        unsigned other_pending = 0;
        bool admitted = !net_tx_multifrag(w,t) ||
                        net_tx_admissible(w,t,&other_pending);
        if(!credit_gate && admitted && t->sent != full(t->count) &&
           inflight + other_pending < (w->peers[t->dst].status.compact ? 6u : WINDOW))
            EARLIER(w->now+1);
    }
#undef EARLIER
    return next;
}

uint32_t will_wcp_progress(const will_wcp_t *w) { return w ? w->progress : 0; }
