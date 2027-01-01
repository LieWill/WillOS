#include "willos/short_trace.h"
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
    w->credit_wait = enabled;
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

static void consume_feedback_stamp(will_wcp_t *, control_t *, bool);
static bool attachable(const control_t *c) {
    return c->type == WILL_WCP_ACK ||
           (c->type == WILL_WCP_WINDOW && c->length == 9 &&
            will_wcp_read_le(c->data + 1, 8));
}
static unsigned feedback_size(const control_t *c) {
    if (c->type == WILL_WCP_WINDOW) return 14;
    return c->length == 1 ? 6 : c->length + 1u;
}
bool net_piggy_turn(const will_wcp_t *w) {
    if (!w->config.piggyback || !w->config.secure || w->control_count != 1 ||
        w->stats.queue_depth[WILL_WCP_P0]) return false;
    const control_t *c = w->control + w->control_cursor;
    return c->dst && w->peers[c->dst].status.online &&
        w->peers[c->dst].status.piggyback &&
        c->target == w->peers[c->dst].status.epoch && attachable(c) &&
        (!c->hold_until || net_piggy_now(w) < c->hold_until);
}
bool net_piggy_candidate(const will_wcp_t *w, const tx_t *tx) {
    if (!net_piggy_turn(w) || !tx->dst || tx->priority == WILL_WCP_P0 ||
        tx->reserved || !tx->reliable || tx->count != 1 || tx->piggy_size)
        return false;
    const control_t *c = w->control + w->control_cursor;
    const peer_t *p = w->peers + tx->dst;
    return c->dst == tx->dst && c->target == p->status.epoch &&
        (size_t)tx->length + feedback_size(c) + WILL_WCP_SHORT_HEADER + WILL_WCP_TAG
         <= p->status.frame_limit;
}
bool net_piggy_idle_hold(const will_wcp_t *w) {
    return net_piggy_turn(w) && w->control[w->control_cursor].hold_until > net_piggy_now(w) &&
           !w->stats.queue_depth[WILL_WCP_P1] && !w->stats.queue_depth[WILL_WCP_P2];
}
static unsigned pack_feedback(const control_t *c, uint8_t out[PIGGY_MAX]) {
    if (c->type == WILL_WCP_WINDOW) {
        out[0] = c->data[0];
        will_wcp_write_le(out + 1, c->transaction, 4);
        memcpy(out + 5, c->data + 1, 8);
        out[13] = 0x81;
        return 14;
    }
    if (c->length == 1) {
        out[0] = c->data[0];
        will_wcp_write_le(out + 1, c->transaction, 4);
        out[5] = 1;
        return 6;
    }
    memcpy(out, c->data, c->length);
    out[c->length] = c->length / 5;
    return c->length + 1u;
}
will_wcp_status_t net_emit_tx(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data, tx_t *tx) {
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
        WST(WST_CREDIT,h->type,h->transaction,h->flags&3);
        net_credit_arm(w,h->flags&3,h->type);
        return WILL_WCP_BUSY;
    }
    uint8_t frame[sizeof(w->expanded)], tag[32];
    h->src = w->config.local_id;
    h->dst = peer->config.id;
    h->epoch = w->config.epoch;
    if (w->config.secure)
        h->flags |= WILL_WCP_AUTH;
    size_t business_length = h->length;
    bool compact = peer->status.compact && peer->status.online &&
                   h->target_epoch == peer->status.epoch &&
                   h->type != WILL_WCP_JOIN && h->type != WILL_WCP_JOIN_REPLY;
    uint8_t extra[PIGGY_MAX];
    unsigned extra_size = 0;
    bool fresh = false;
    if (compact && tx && peer->status.piggyback && w->config.piggyback) {
        if (tx->piggy_size && tx->count == 1) {
            extra_size = tx->piggy_size;
            memcpy(extra, tx->piggy, extra_size);
        } else if (net_piggy_candidate(w, tx)) {
            extra_size = pack_feedback(w->control + w->control_cursor, extra);
            fresh = true;
        }
    }
    will_wcp_header_t wire = *h;
    if (extra_size) {
        wire.flags |= WILL_WCP_PIGGYBACK;
        wire.length += extra_size;
    }
    size_t length = WILL_WCP_HEADER + wire.length;
    if (!(compact ? will_wcp_encode_compact_header(frame, sizeof(frame), &wire)
                  : will_wcp_encode(frame, sizeof(frame), &wire)))
        return WILL_WCP_INVALID;
    if (business_length)
        memcpy(frame + WILL_WCP_HEADER, data, business_length);
    if (extra_size)
        memcpy(frame + WILL_WCP_HEADER + business_length, extra, extra_size);
    if (w->config.secure) {
#ifdef WILL_SHORT_TRACE
        uint32_t seal_begin=will_st_time();
#endif
        if (!w->config.transport.hmac(w->config.transport.ctx, peer->key,
                                      sizeof(peer->key), frame, length, tag))
            return WILL_WCP_IO;
        WST(WST_H_TX,h->type,h->transaction,will_st_time()-seal_begin);
        memcpy(frame + length, tag, WILL_WCP_TAG);
        length += WILL_WCP_TAG;
    }
    if (compact)
        length = will_wcp_compact(frame, length, &wire);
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
        if (fresh) {
            control_t *c = w->control + w->control_cursor;
            memcpy(tx->piggy, extra, extra_size);
            tx->piggy_size = extra_size;
            ++w->stats.piggyback_tx;
            if (c->type == WILL_WCP_WINDOW) ++w->stats.piggyback_window_items;
            else w->stats.piggyback_ack_items += extra[extra_size-1];
            consume_feedback_stamp(w, c, true);
            w->control_cursor = (w->control_cursor + 1) % CONTROL_SLOTS;
            --w->control_count;
            w->feedback_overtakes = 0;
        } else if (extra_size) ++w->stats.piggyback_reused;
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
    return net_control_hold(w, dst, type, target, transaction, data, length, 0);
}
bool net_control_hold(will_wcp_t *w, uint8_t dst, uint8_t type, uint64_t target,
                 uint32_t transaction, const uint8_t *data, uint8_t length,
                 uint64_t hold_until) {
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
                    old->hold_until = 0; /* never postpone queued progress */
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
            if (hold_until < old->hold_until) old->hold_until = hold_until;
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
                     .hold_until = hold_until,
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
    if (status == WILL_WCP_OK && c->hold_until) ++w->stats.piggyback_fallback;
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

static bool unpack_feedback(will_wcp_t *w, peer_t *p, will_wcp_header_t *h,
                            const uint8_t *data) {
    if (!w->config.secure || !w->config.piggyback || !p->status.piggyback ||
        !h->length) return false;
    unsigned tag = data[h->length - 1], n = tag == 0x81 ? 1u : tag;
    bool window = tag == 0x81;
    if (!window && (!n || n > 5)) return false;
    unsigned size = window ? 14u : n * 5u + 1;
    if (size > h->length) return false;
    const uint8_t *extra = data + h->length - size;
    /* Validate the entire footer before any callback, avoiding partial ACK. */
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *item = extra + i * 5;
        if (item[0] > WILL_WCP_P2 || !will_wcp_read_le(item + 1, 4))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (!memcmp(extra + j*5, item, 5)) return false;
    }
    if (window && !will_wcp_read_le(extra + 5, 8)) return false;
    /* Feedback is bound to the authenticated peer/boot pair and lane+seq.
     * Reuse normal matching/sent-mask/duplicate checks, not RPC IDs. */
    will_wcp_header_t f = *h;
    f.flags = WILL_WCP_AUTH;
    f.type = window ? WILL_WCP_WINDOW : WILL_WCP_ACK;
    f.length = window ? 9 : 1;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *item = extra + i * 5;
        f.transaction = will_wcp_read_le(item + 1, 4);
        uint8_t payload[9] = {item[0]};
        if (window) memcpy(payload + 1, item + 5, 8);
        net_handle_reply(w, &f, payload);
    }
    ++w->stats.piggyback_rx;
    h->length -= size;
    h->flags &= ~WILL_WCP_PIGGYBACK;
    return true;
}

enum { BC_HEAD=24, BC_ENTRY=1+WILL_WCP_TAG };
void will_wcp_page_mode(will_wcp_t *w,bool enabled) { if(w) w->page_mode=enabled; }
bool will_wcp_last_rx(const will_wcp_t *w,uint8_t id,uint64_t *ms) {
    if(!w || !ms || !id || id>WILL_WCP_MAX_NODES || !w->peers[id].has_last_rx) return false;
    *ms=w->peers[id].last_rx; return true;
}
will_wcp_status_t will_wcp_broadcast(will_wcp_t *w,will_wcp_type_t type,uint32_t transaction,const void *data,size_t length) {
    if(!w || !w->running || !w->config.secure || (type!=WILL_WCP_PAGE_LEASE && type!=WILL_WCP_P2P_TAKEN) ||
       (length && !data) || length>UINT16_MAX || w->broadcast_sequence==UINT32_MAX) return WILL_WCP_INVALID;
    unsigned count=0; size_t limit=w->frame_limit;
    for(unsigned id=1;id<=WILL_WCP_MAX_NODES;++id) {
        peer_t *p=&w->peers[id];
        if(p->config.id && p->status.online) {
            ++count;
            if(p->status.frame_limit<limit) limit=p->status.frame_limit;
        }
    }
    if(!count) return WILL_WCP_OFFLINE;
    if(BC_HEAD+length+count*BC_ENTRY>limit) return WILL_WCP_INVALID;
    uint8_t frame[WILL_WCP_MAX_FRAME],saved[9],tag[32];
    frame[0]='W'; frame[1]='B'; frame[2]=1; frame[3]=type; frame[4]=w->config.local_id; frame[5]=count;
    will_wcp_write_le(frame+6,length,2); will_wcp_write_le(frame+8,++w->broadcast_sequence,4);
    will_wcp_write_le(frame+12,transaction,4); will_wcp_write_le(frame+16,w->config.epoch,8);
    if(length) memcpy(frame+BC_HEAD,data,length);
    size_t common=BC_HEAD+length,off=common;
    for(unsigned id=1;id<=WILL_WCP_MAX_NODES;++id) {
        peer_t *p=&w->peers[id]; if(!p->config.id || !p->status.online) continue;
        if(off>common) memcpy(saved,frame+common,9);
        frame[common]=id; will_wcp_write_le(frame+common+1,p->status.epoch,8);
        bool ok=w->config.transport.hmac(w->config.transport.ctx,p->key,sizeof(p->key),frame,common+9,tag);
        if(off>common) memcpy(frame+common,saved,9);
        if(!ok) return WILL_WCP_IO;
        frame[off]=id; memcpy(frame+off+1,tag,WILL_WCP_TAG); off+=BC_ENTRY;
    }
    static const uint8_t mac[6]={255,255,255,255,255,255};
    will_wcp_status_t result=w->config.transport.send(w->config.transport.ctx,mac,frame,off);
    if(result==WILL_WCP_OK) { ++w->stats.tx_frames; w->stats.tx_bytes+=off; if(w->trace) ++w->trace->tx[type]; }
    return result;
}
static void receive_broadcast(will_wcp_t *w,const uint8_t mac[6],const uint8_t *f,size_t n) {
    if(!w->config.secure || n<BC_HEAD || f[2]!=1 || (f[3]!=WILL_WCP_PAGE_LEASE && f[3]!=WILL_WCP_P2P_TAKEN) ||
       !f[4] || f[4]>WILL_WCP_MAX_NODES || f[4]==w->config.local_id || !f[5] || f[5]>WILL_WCP_MAX_NODES-1) { ++w->stats.invalid; return; }
    size_t common=BC_HEAD+(size_t)will_wcp_read_le(f+6,2);
    if(common>n || n-common!=(size_t)f[5]*BC_ENTRY) { ++w->stats.invalid; return; }
    peer_t *p=&w->peers[f[4]];
    if(!p->config.id || memcmp(mac,p->config.mac,6) || !p->status.online || will_wcp_read_le(f+16,8)!=p->status.epoch) { ++w->stats.auth_failed; return; }
    const uint8_t *entry=NULL; uint16_t seen=0;
    for(unsigned i=0;i<f[5];++i) {
        const uint8_t *e=f+common+i*BC_ENTRY;
        if(!e[0] || e[0]>WILL_WCP_MAX_NODES || e[0]==f[4] || (seen & (1u<<e[0]))) { ++w->stats.invalid; return; }
        seen|=1u<<e[0]; if(e[0]==w->config.local_id) entry=e;
    }
    if(!entry) return;
    uint8_t tag[32],diff=0;
    memcpy(w->expanded,f,common); w->expanded[common]=w->config.local_id;
    will_wcp_write_le(w->expanded+common+1,w->config.epoch,8);
    if(!w->config.transport.hmac(w->config.transport.ctx,p->key,sizeof(p->key),w->expanded,common+9,tag)) { ++w->stats.auth_failed; return; }
    for(unsigned i=0;i<WILL_WCP_TAG;++i) diff|=tag[i]^entry[1+i];
    if(diff) { ++w->stats.auth_failed; return; }
    uint32_t seq=(uint32_t)will_wcp_read_le(f+8,4);
    if(!seq || seq<=p->broadcast_rx) { ++w->stats.duplicates; return; }
    p->broadcast_rx=seq; p->last_rx=w->now; p->has_last_rx=true; p->status.seen_ms=w->now;
    ++w->stats.rx_frames; w->stats.rx_bytes+=n; ++w->progress;
    if(w->trace) ++w->trace->rx[f[3]];
    if(w->handlers[f[3]].fn) {
        will_wcp_message_t m={.peer=f[4],.type=(will_wcp_type_t)f[3],.transaction=(uint32_t)will_wcp_read_le(f+12,4),.data=f+BC_HEAD,.length=common-BC_HEAD};
        w->handlers[f[3]].fn(w,&m,w->handlers[f[3]].ctx);
    }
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
    if (frame && length>=2 && frame[0]=='W' && frame[1]=='B') {
        if(length<=w->frame_limit) receive_broadcast(w,mac,frame,length); else ++w->stats.invalid;
        return;
    }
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
#ifdef WILL_SHORT_TRACE
        uint32_t check_begin=will_st_time();
#endif
        size_t signed_length = length - WILL_WCP_TAG;
        if (!w->config.transport.hmac(w->config.transport.ctx, p->key,
                                      sizeof(p->key), frame, signed_length,
                                      tag)) {
            ++w->stats.auth_failed;
            return;
        }
        for (unsigned i = 0; i < WILL_WCP_TAG; ++i)
            diff |= tag[i] ^ frame[signed_length + i];
        WST(WST_H_RX,h.type,h.transaction,will_st_time()-check_begin);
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
            bool piggy = extended && w->config.secure && w->config.piggyback &&
                         (h.transaction & PIGGY_CAP);
            bool p2p_ack = extended && w->config.secure && (h.transaction & P2P_ACK_CAP);
            bool taken = p2p_ack && w->config.p2p_taken_ack && (h.transaction & P2P_TAKEN_CAP);
            will_wcp_write_le(reply, w->frame_limit | (piggy ? PIGGY_CAP : 0) |
                              (p2p_ack ? P2P_ACK_CAP : 0) |
                              (taken ? P2P_TAKEN_CAP : 0), 2);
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
        bool piggy = (remote & PIGGY_CAP) != 0;
        bool p2p_ack = (remote & P2P_ACK_CAP) != 0;
        bool taken = (remote & P2P_TAKEN_CAP) != 0;
        remote &= ~((size_t)(PIGGY_CAP | P2P_ACK_CAP | P2P_TAKEN_CAP));
        if (remote > WILL_WCP_MAX_FRAME || remote < 250)
            return;
        p->status.frame_limit = remote < w->frame_limit ? remote : w->frame_limit;
        p->status.compact = w->config.secure && p->status.frame_limit > 250;
        if (h.epoch != p->status.epoch) {
            net_lose_peer(w, p);
            memset(p->replay, 0, sizeof(p->replay));
            p->broadcast_rx=0;
            memset(p->liveness_rx,0,sizeof(p->liveness_rx));
            p->status.epoch = h.epoch;
            p->heartbeat_rx = 0;
        }
        if (h.sequence > p->heartbeat_rx)
            p->heartbeat_rx = h.sequence;
        p->challenge = 0;
        p->status.piggyback = piggy && w->config.secure && w->config.piggyback &&
                              p->status.compact;
        p->p2p_ack = p2p_ack && w->config.secure && p->status.compact;
        p->p2p_taken_ack = taken && p->p2p_ack && w->config.p2p_taken_ack;
        p->status.online = true;
        p->last_rx=w->now; p->has_last_rx=true;
        p->status.seen_ms = w->now;
        return;
    }
    if (!p->status.online || p->status.epoch != h.epoch) {
        ++w->stats.invalid;
        return;
    }
    if ((h.flags & WILL_WCP_PIGGYBACK) &&
        (!compact || !unpack_feedback(w, p, &h, data))) {
        ++w->stats.invalid;
        return;
    }
    /* Distinct monotonic spaces: control and three application lanes.
     * Duplicated or reordered frames cannot extend the liveness clock. */
    unsigned live_lane = h.type <= WILL_WCP_TIME ? 3 : h.flags & 3;
    if (h.sequence > p->liveness_rx[live_lane]) {
        p->liveness_rx[live_lane] = h.sequence;
        p->last_rx = w->now; p->has_last_rx = true;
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
