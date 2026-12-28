#include "net_internal.h"

bool will_wcp_set_feedback_priority(will_wcp_t *w, bool enabled) {
    if (!w) return false;
    w->feedback_priority = enabled;
    w->feedback_overtakes = 0;
    return true;
}

bool will_wcp_set_lane_preflight(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && !w->config.transport.can_send_lane)) return false;
    w->lane_preflight = enabled;
    return true;
}

bool will_wcp_set_credit_wait(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && (!w->config.transport.credit_waiting ||
                           !w->config.transport.can_send_lane))) return false;
    w->config.credit_wait = w->credit_wait = enabled;
    memset(w->credit_blocked, 0, sizeof(w->credit_blocked));
    return true;
}

bool net_credit_gate(const will_wcp_t *w, unsigned group) {
    return w->credit_wait && w->credit_blocked[group] &&
        w->config.transport.credit_waiting(w->config.transport.ctx,
            w->credit_lane[group], w->credit_type[group]);
}

void net_credit_arm(will_wcp_t *w,uint8_t lane,uint8_t type) {
    if (!w->credit_wait || !w->config.transport.credit_waiting(
            w->config.transport.ctx,lane,type)) return;
    unsigned first = lane == UINT8_MAX ? 0 : lane ? 1 : 0;
    unsigned last = lane == UINT8_MAX ? 1 : first;
    for (unsigned group = first; group <= last; ++group) {
        if (!w->credit_blocked[group]) w->credit_since[group] = w->now;
        if (!w->credit_blocked[group] && w->trace) {
            ++w->trace->credit_wait_armed;
            ++w->trace->credit_wait_lane_armed[group];
        }
        w->credit_blocked[group]=true;
        w->credit_lane[group]=lane;
        w->credit_type[group]=type;
    }
}

bool net_credit_defer(will_wcp_t *w, unsigned group) {
    if (!w->credit_blocked[group]) return false;
    if (net_credit_gate(w, group)) {
        if (w->trace) { ++w->trace->credit_wait_suppressed; ++w->trace->credit_wait_lane_suppressed[group]; }
        return true;
    }
    if (w->trace) {
        ++w->trace->credit_wait_released;
        ++w->trace->credit_wait_lane_released[group];
        w->trace->credit_wait_ms[group] += w->now - w->credit_since[group];
    }
    w->credit_blocked[group]=false;
    return false;
}

uint64_t net_trace_now_us(will_wcp_t *w) {
    return w->config.transport.now_us ? w->config.transport.now_us(w->config.transport.ctx)
                                      : w->now * UINT64_C(1000);
}

void net_trace_retry(will_wcp_t *w,const tx_t *tx,unsigned fragment,uint64_t stamp) {
    will_wcp_trace_t *t=w->trace;
    if (!t || !stamp || fragment>=tx->count) return;
    size_t slot=(size_t)(tx-w->tx);
    _Static_assert(TX_SLOTS<=24,"retry trace slot count");
    t->retry_event_us[slot]=stamp; t->retry_event_ticket[slot]=tx->ticket;
    t->retry_event_fragment[slot]=(uint8_t)fragment;
}

void net_trace_feedback(will_wcp_t *w,const tx_t *tx,uint8_t type,uint64_t received) {
    will_wcp_trace_t *t=w->trace;
    const uint64_t arrive=w->feedback_enqueue_us, dispatch=w->feedback_dispatch_us;
    if (!t || !w->config.secure || !arrive || dispatch<arrive ||
        (type!=WILL_WCP_ACK && type!=WILL_WCP_WINDOW)) return;
    ++t->feedback_observed;
    for (unsigned f=0; f<tx->count; ++f) {
        if ((received & bit(f)) && (tx->sent & bit(f)) &&
            !(tx->acknowledged & bit(f)) && tx->deadline[f] &&
            dispatch / 1000 >= tx->deadline[f]) {
            ++t->feedback_due_before_dispatch;
            if (w->draining_feedback && !(tx->fast & bit(f)) &&
                tx->busy_until <= w->now && arrive / 1000 <= tx->deadline[f] &&
                (t->retry_event_ticket[tx-w->tx] != tx->ticket ||
                 t->retry_event_us[tx-w->tx] < arrive))
                ++t->feedback_due_retry_avoided;
            break;
        }
    }
    uint64_t wait=dispatch-arrive;
    uint32_t wait32=wait>UINT32_MAX?UINT32_MAX:(uint32_t)wait;
    t->feedback_dispatch_us_total+=wait32;
    if (wait32>t->feedback_dispatch_us_max) t->feedback_dispatch_us_max=wait32;
    size_t slot=(size_t)(tx-w->tx);
    unsigned frag=t->retry_event_fragment[slot];
    if (!tx->ticket || t->retry_event_ticket[slot]!=tx->ticket ||
        frag>=tx->count || !(received&bit(frag))) return;
    const uint64_t retry=t->retry_event_us[slot];
    t->retry_event_ticket[slot]=0; /* consume once, even when ACK batching */
    ++t->feedback_retry_ordered;
    if (arrive<retry && retry<dispatch) {
        if(type==WILL_WCP_ACK) ++t->feedback_retry_late_ack;
        else ++t->feedback_retry_late_window;
    } else if (retry==arrive || retry>=dispatch) ++t->feedback_retry_ambiguous;
}

will_wcp_status_t net_emit_tx(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data, const tx_t *tx) {
    if ((w->lane_preflight || w->credit_wait) && !w->config.transport.can_send_lane(
            w->config.transport.ctx, h->flags & 3, h->type)) {
        if (w->trace) {
            ++w->trace->preflight_blocked[h->flags & 3];
            if (h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK ||
                h->type == WILL_WCP_WINDOW || h->type == WILL_WCP_CANCEL ||
                h->type == WILL_WCP_JOIN || h->type == WILL_WCP_JOIN_REPLY ||
                h->type == WILL_WCP_HEARTBEAT || h->type == WILL_WCP_LEAVE ||
                h->type == WILL_WCP_TIME) ++w->trace->preflight_control_blocked;
        }
        net_credit_arm(w,h->flags&3,h->type);
        return WILL_WCP_BUSY;
    }
    uint8_t frame[sizeof(w->expanded)], tag[32];
    h->src = w->config.local_id;
    h->dst = peer->config.id;
    h->epoch = w->config.epoch;
    if (w->config.secure)
        h->flags |= WILL_WCP_AUTH;
    size_t length = WILL_WCP_HEADER + h->length;
    bool compact = peer->status.compact && peer->status.online &&
                   h->target_epoch == peer->status.epoch &&
                   h->type != WILL_WCP_JOIN && h->type != WILL_WCP_JOIN_REPLY;
    if (!(compact ? will_wcp_encode_compact_header(frame, sizeof(frame), h)
                  : will_wcp_encode(frame, sizeof(frame), h)))
        return WILL_WCP_INVALID;
    if (h->length)
        memcpy(frame + WILL_WCP_HEADER, data, h->length);
    if (w->config.secure) {
        if (!w->config.transport.hmac(w->config.transport.ctx, peer->key,
                                      sizeof(peer->key), frame, length, tag))
            return WILL_WCP_IO;
        memcpy(frame + length, tag, WILL_WCP_TAG);
        length += WILL_WCP_TAG;
    }
    if (compact)
        length = will_wcp_compact(frame, length, h);
    if (length > w->frame_limit)
        return WILL_WCP_INVALID;
    /* Encoding/authentication may have crossed an absolute deadline.
     * Only the caller owns completion; do not invoke callbacks here. */
    if (tx && w->config.transport.deadline_now_ms &&
        net_tx_expired(w, tx, w->config.transport.deadline_now_ms(w->config.transport.ctx)))
        return WILL_WCP_TIMEOUT;
    will_wcp_status_t result = w->config.transport.send(
        w->config.transport.ctx, peer->config.mac, frame, length);
    if (result == WILL_WCP_OK) {
        if (frame[0] == WILL_WCP_SHORT)
            ++w->stats.compact_tx;
        if (h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK ||
            h->type == WILL_WCP_WINDOW)
            peer->last_activity_tx = w->now;
        ++w->stats.tx_frames;
        w->stats.tx_bytes += length;
        if (w->trace && h->type < WILL_WCP_TYPE_COUNT) {
            will_wcp_trace_t *t = w->trace;
            ++t->tx[h->type];
            if (h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK)
                t->ack_items += h->length == 1 ? 1u : h->length / 5u;
            if (h->type == WILL_WCP_WINDOW) ++t->window_items;
            if (h->type == WILL_WCP_TIME && h->length)
                data[0] ? ++t->time_replies : ++t->time_requests;
        }
    } else if (result == WILL_WCP_BUSY) {
        if (w->trace) ++w->trace->submit_busy;
    } else {
        ++w->stats.tx_errors;
    }
    return result;
}

static void stamp_feedback(will_wcp_t *w, control_t *c) {
    will_wcp_trace_t *t = w->trace;
    if (!t) return;
    size_t slot = (size_t)(c - w->control);
    _Static_assert(CONTROL_SLOTS <= 16, "trace control slots");
    t->control_stamp_valid &= ~(UINT32_C(1) << slot);
    if (c->type == WILL_WCP_ACK || c->type == WILL_WCP_NACK || c->type == WILL_WCP_WINDOW) {
        t->control_enqueued_ms[slot] = (uint32_t)w->now;
        t->control_stamp_valid |= UINT32_C(1) << slot;
    }
}

static void consume_feedback_stamp(will_wcp_t *w, control_t *c, bool sent) {
    will_wcp_trace_t *t = w->trace;
    if (!t) return;
    size_t slot = (size_t)(c - w->control);
    uint32_t bit = UINT32_C(1) << slot;
    if (!(t->control_stamp_valid & bit)) return;
    t->control_stamp_valid &= ~bit;
    if (!sent) return;
    uint32_t wait = (uint32_t)w->now - t->control_enqueued_ms[slot];
    if (c->type == WILL_WCP_ACK || c->type == WILL_WCP_NACK) {
        ++t->feedback_ack_sent;
        t->feedback_ack_wait_ms_total += wait;
        if (wait > t->feedback_ack_wait_ms_max) t->feedback_ack_wait_ms_max = wait;
    } else if (c->type == WILL_WCP_WINDOW) {
        ++t->feedback_window_sent;
        t->feedback_window_wait_ms_total += wait;
        if (wait > t->feedback_window_wait_ms_max) t->feedback_window_wait_ms_max = wait;
    }
}

bool net_control(will_wcp_t *w, uint8_t dst, uint8_t type, uint64_t target,
                 uint32_t transaction, const uint8_t *data, uint8_t length) {
    bool terminal = (type == WILL_WCP_ACK || type == WILL_WCP_NACK) &&
                    length == 1 && transaction && data[0] <= WILL_WCP_P2;
    bool aggregate = terminal && w->config.secure && w->peers[dst].status.compact;
    if ((type == WILL_WCP_WINDOW && length == 9) || terminal) {
        control_t *batch = NULL;
        for (unsigned i = 0; i < w->control_count; ++i) {
            control_t *old = &w->control[(w->control_cursor + i) % CONTROL_SLOTS];
            if (old->dst != dst || old->target != target)
                continue;
            if (old->type == WILL_WCP_WINDOW && old->transaction == transaction &&
                old->data[0] == data[0]) {
                if (terminal) {
                    /* A terminal result supersedes the queued progress for
                     * this message. A lost terminal ACK is still repaired
                     * by retransmitting the final missing fragment. */
                    old->type = type;
                    old->length = 1;
                    stamp_feedback(w, old);
                } else {
                    uint64_t merged = will_wcp_read_le(old->data + 1, 8) |
                                      will_wcp_read_le(data + 1, 8);
                    will_wcp_write_le(old->data + 1, merged, 8);
                }
                ++w->stats.windows_merged;
                return true;
            }
            if (!aggregate || old->type != type)
                continue;
            if (old->length == 1) {
                if (old->transaction == transaction && old->data[0] == data[0]) {
                    ++w->stats.acks_merged;
                    return true;
                }
            } else {
                for (unsigned pos = 0; pos < old->length; pos += 5)
                    if (old->data[pos] == data[0] &&
                        will_wcp_read_le(old->data + pos + 1, 4) == transaction) {
                        ++w->stats.acks_merged;
                        return true;
                    }
            }
            if ((size_t)old->length + 5 <= sizeof(old->data) && !batch)
                batch = old;
        }
        if (batch) {
            if (batch->length == 1) {
                will_wcp_write_le(batch->data + 1, batch->transaction, 4);
                batch->length = 5;
            }
            batch->data[batch->length] = data[0];
            will_wcp_write_le(batch->data + batch->length + 1, transaction, 4);
            batch->length += 5;
            ++w->stats.acks_merged;
            return true;
        }
    }
    if (w->control_count == CONTROL_SLOTS || w->control_sequence == UINT32_MAX) {
        if (w->trace && w->control_count == CONTROL_SLOTS) ++w->trace->control_full;
        return false;
    }
    control_t *c =
        &w->control[(w->control_cursor + w->control_count++) % CONTROL_SLOTS];
    *c = (control_t){.dst = dst,
                     .type = type,
                     .target = target,
                     .sequence = ++w->control_sequence,
                     .transaction = transaction,
                     .length = length};
    if (length)
        memcpy(c->data, data, length);
    stamp_feedback(w, c);
    return true;
}

static bool feedback_type(uint8_t type) {
    return type == WILL_WCP_ACK || type == WILL_WCP_NACK || type == WILL_WCP_WINDOW;
}
static bool ordinary_maintenance(uint8_t type) {
    return type == WILL_WCP_TIME || type == WILL_WCP_HEARTBEAT;
}
static size_t feedback_offset(const will_wcp_t *w) {
    if (!w->feedback_priority || !w->config.secure || w->feedback_overtakes >= 2)
        return 0;
    /* Scan only through ordinary maintenance. Never cross JOIN/LEAVE,
     * CANCEL, an earlier feedback, or any other protocol dependency. */
    const control_t *head = &w->control[w->control_cursor];
    for (unsigned i = 0; i < w->control_count; ++i) {
        const control_t *c = &w->control[(w->control_cursor + i) % CONTROL_SLOTS];
        if (c->dst != head->dst || c->target != head->target) break;
        if (feedback_type(c->type)) return i;
        if (!ordinary_maintenance(c->type)) break;
    }
    return 0;
}
static void move_control(will_wcp_t *w, size_t to, size_t from) {
    w->control[to] = w->control[from];
    if (w->trace) {
        will_wcp_trace_t *t = w->trace;
        const uint32_t dst = UINT32_C(1) << to, src = UINT32_C(1) << from;
        if (t->control_stamp_valid & src) {
            t->control_enqueued_ms[to] = t->control_enqueued_ms[from];
            t->control_stamp_valid |= dst;
        } else t->control_stamp_valid &= ~dst;
    }
}
net_send_step_t net_send_control(will_wcp_t *w) {
    if (!w->control_count)
        return NET_SEND_NONE;
    size_t offset = feedback_offset(w);
    control_t *c = &w->control[(w->control_cursor + offset) % CONTROL_SLOTS];
    peer_t *peer = &w->peers[c->dst];
    will_wcp_header_t h = {.target_epoch = c->target,
                           .sequence = c->sequence,
                           .transaction = c->transaction,
                           .type = c->type,
                           .count = 1,
                           .length = c->length};
    if (c->type == WILL_WCP_TIME)
        will_wcp_write_le(c->data + (c->data[0] ? 17 : 1), w->now, 8);
    will_wcp_status_t status = net_emit(w, peer, &h, c->data);
    if (status == WILL_WCP_BUSY)
        return NET_SEND_BUSY;
    consume_feedback_stamp(w, c, status == WILL_WCP_OK);
    if (status == WILL_WCP_OK && c->type == WILL_WCP_TIME && !c->data[0])
        peer->time_sent = w->now;
    if (offset) {
        if (status == WILL_WCP_OK && w->trace) ++w->trace->feedback_priority_overtakes;
        ++w->feedback_overtakes;
        /* Preserve relative FIFO order while removing a selected entry.
         * Stamps are indexed by physical slots and must move too. */
        for (size_t i = offset; i > 0; --i)
            move_control(w, (w->control_cursor + i) % CONTROL_SLOTS,
                         (w->control_cursor + i - 1) % CONTROL_SLOTS);
    } else {
        if (w->feedback_priority && w->feedback_overtakes >= 2 &&
            status == WILL_WCP_OK && w->trace) ++w->trace->feedback_priority_fairness;
        w->feedback_overtakes = 0;
    }
    if (w->trace)
        w->trace->control_stamp_valid &= ~(UINT32_C(1) << w->control_cursor);
    w->control_cursor = (w->control_cursor + 1) % CONTROL_SLOTS;
    --w->control_count;
    return NET_SEND_PROGRESS;
}

static void receive_frame(will_wcp_t *w,const uint8_t mac[6],const uint8_t *frame,size_t length);

void will_wcp_receive_observed(will_wcp_t *w,const uint8_t mac[6],
                               const uint8_t *frame,size_t length,
                               uint64_t enqueue_us,uint64_t dispatch_us) {
    if (!w) return;
    const uint64_t old_arrive=w->feedback_enqueue_us,old_dispatch=w->feedback_dispatch_us;
    w->feedback_enqueue_us=enqueue_us; w->feedback_dispatch_us=dispatch_us;
    receive_frame(w,mac,frame,length);
    w->feedback_enqueue_us=old_arrive; w->feedback_dispatch_us=old_dispatch;
}

void will_wcp_receive(will_wcp_t *w,const uint8_t mac[6],const uint8_t *frame,size_t length) {
    will_wcp_receive_observed(w,mac,frame,length,0,0);
}

static void receive_frame(will_wcp_t *w, const uint8_t mac[6], const uint8_t *frame,
                          size_t length) {
    if (!w || !w->running || !mac)
        return;
    will_wcp_header_t h;
    size_t header;
    if (length > w->frame_limit || !will_wcp_inspect(frame, length, &h, &header) ||
        h.dst != w->config.local_id) {
        ++w->stats.invalid;
        return;
    }
    peer_t *p = &w->peers[h.src];
    if (!p->config.id || memcmp(p->config.mac, mac, 6) ||
        !!(h.flags & WILL_WCP_AUTH) != w->config.secure) {
        ++w->stats.auth_failed;
        return;
    }
    bool compact = header != WILL_WCP_HEADER;
    size_t wire_length = length;
    if (compact) {
        if (!p->status.online || !p->status.compact ||
            length > p->status.frame_limit ||
            h.stride > p->status.frame_limit - header - WILL_WCP_TAG) {
            ++w->stats.invalid;
            return;
        }
        h.epoch = p->status.epoch;
        h.target_epoch = w->config.epoch;
        if (!will_wcp_encode_compact_header(w->expanded, sizeof(w->expanded), &h))
            return;
        memcpy(w->expanded + WILL_WCP_HEADER, frame + header, length - header);
        frame = w->expanded;
        length += WILL_WCP_HEADER - header;
    }
    if (w->config.secure) {
        uint8_t tag[32], diff = 0;
        size_t signed_length = length - WILL_WCP_TAG;
        if (!w->config.transport.hmac(w->config.transport.ctx, p->key,
                                      sizeof(p->key), frame, signed_length,
                                      tag)) {
            ++w->stats.auth_failed;
            return;
        }
        for (unsigned i = 0; i < WILL_WCP_TAG; ++i)
            diff |= tag[i] ^ frame[signed_length + i];
        if (diff) {
            ++w->stats.auth_failed;
            return;
        }
    }
    if ((h.type != WILL_WCP_JOIN || h.target_epoch) &&
        h.target_epoch != w->config.epoch) {
        ++w->stats.invalid;
        return;
    }
    ++w->stats.rx_frames;
    if (w->trace && h.type < WILL_WCP_TYPE_COUNT) ++w->trace->rx[h.type];
    ++w->progress;
    w->stats.rx_bytes += wire_length;
    if (compact)
        ++w->stats.compact_rx;
    const uint8_t *data = frame + WILL_WCP_HEADER;
    if (h.type == WILL_WCP_JOIN) {
        if (!h.length && w->config.secure && p->status.online &&
            h.epoch > p->status.epoch) {
            net_lose_peer(w, p);
            p->next_probe = w->now;
        }
        if (!h.length && h.epoch >= p->status.epoch) {
            uint8_t reply[2];
            bool extended = (h.transaction >> 16) == 0x5743 &&
                            (uint16_t)h.transaction > 250 && w->frame_limit > 250;
            will_wcp_write_le(reply, w->frame_limit, 2);
            net_control(w, h.src, WILL_WCP_JOIN_REPLY, h.epoch, h.sequence,
                        reply, extended ? 2 : 0);
        }
        return;
    }
    if (h.type == WILL_WCP_JOIN_REPLY) {
        if ((h.length && h.length != 2) || !p->challenge || p->challenge != h.transaction ||
            h.epoch < p->status.epoch)
            return;
        size_t remote = h.length ? will_wcp_read_le(data, 2) : 250;
        if (remote > WILL_WCP_MAX_FRAME || remote < 250)
            return;
        p->status.frame_limit = remote < w->frame_limit ? remote : w->frame_limit;
        p->status.compact = w->config.secure && p->status.frame_limit > 250;
        if (h.epoch != p->status.epoch) {
            net_lose_peer(w, p);
            memset(p->replay, 0, sizeof(p->replay));
            p->status.epoch = h.epoch;
            p->heartbeat_rx = 0;
        }
        if (h.sequence > p->heartbeat_rx)
            p->heartbeat_rx = h.sequence;
        p->challenge = 0;
        p->status.online = true;
        p->status.seen_ms = w->now;
        return;
    }
    if (!p->status.online || p->status.epoch != h.epoch) {
        ++w->stats.invalid;
        return;
    }
    switch (h.type) {
    case WILL_WCP_HEARTBEAT:
        if (!h.length && h.sequence > p->heartbeat_rx) {
            p->heartbeat_rx = h.sequence;
            p->status.seen_ms = w->now;
        }
        break;
    case WILL_WCP_LEAVE:
        if (!h.length && h.sequence > p->heartbeat_rx) {
            p->heartbeat_rx = h.sequence;
            net_lose_peer(w, p);
        }
        break;
    case WILL_WCP_ACK:
    case WILL_WCP_NACK:
    case WILL_WCP_WINDOW:
        net_handle_reply(w, &h, data);
        break;
    case WILL_WCP_CANCEL:
        if (h.length == 1 && data[0] <= WILL_WCP_P2 && h.transaction &&
            !net_replay_result(&p->replay[data[0]], h.transaction)) {
            net_record(&p->replay[data[0]], h.transaction, false);
            for (unsigned i = 0; i < RX_SLOTS; ++i)
                if (w->rx[i].header.src == h.src &&
                    w->rx[i].header.sequence == h.transaction &&
                    (w->rx[i].header.flags & 3) == data[0])
                    net_release(w, &w->rx[i]);
        }
        break;
    case WILL_WCP_TIME:
        net_sync_clock(w, p, &h, data);
        break;
    default:
        net_application(w, p, &h, data, compact);
        break;
    }
}
