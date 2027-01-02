#include "willos/short_trace.h"
#include "willos/flow_trace.h"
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

bool will_wcp_set_data_headroom(will_wcp_t *w,bool enabled){
    if(!w) return false;
    if(enabled){
        if(!w->running || !w->credit_wait || !w->config.transport.set_data_headroom)
            return false;
        if(w->data_headroom) return true;
        if(!w->config.transport.set_data_headroom(w->config.transport.ctx,false))
            return false;
    }else if(w->data_headroom && w->config.transport.set_data_headroom){
        w->config.transport.set_data_headroom(w->config.transport.ctx,false);
    }
    w->headroom_ready=false;w->data_headroom=enabled;
    return true;
}
bool will_wcp_set_headroom_business_only(will_wcp_t *w,bool enabled){
    if(!w)return false;
    if(w->headroom_business_only==enabled)return true;
    /* A policy switch never retains a cap based on the prior classification.
     * The next owner flush recomputes actual eligibility. */
    if(w->data_headroom && w->headroom_ready){
        w->config.transport.set_data_headroom(w->config.transport.ctx,false);
        w->headroom_ready=false;
    }
    w->headroom_business_only=enabled;
    return true;
}
void net_data_headroom(will_wcp_t *w,bool ready){
    if(!w || !w->data_headroom || w->headroom_ready==ready) return;
    if(w->config.transport.set_data_headroom(w->config.transport.ctx,ready))
        w->headroom_ready=ready;
}
bool will_wcp_control_credit_ready(const will_wcp_t *w){
    return w && w->running && !w->stopping && w->config.transport.control_credit_ready &&
        w->config.transport.control_credit_ready(w->config.transport.ctx);
}

bool will_wcp_set_credit_wait(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && (!w->config.transport.credit_waiting ||
                           !w->config.transport.can_send_lane))) return false;
    if(!enabled && w->data_headroom) will_wcp_set_data_headroom(w,false);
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
static void move_control(will_wcp_t *, size_t, size_t);

/* Old 1..5 ACK and 0x81 WINDOW footers stay unchanged.
 * Mixed format 0x80 | body size (5..25), with records of
 * kind<<2|lane, sequence LE32, plus received LE64 for WINDOW.
 * The carrier HMAC covers every record and both session epochs. */
static unsigned mux_kind(uint8_t type) {
    switch (type) {
    case WILL_WCP_ACK: return 1;
    case WILL_WCP_NACK: return 2;
    case WILL_WCP_WINDOW: return 3;
    default: return 0;
    }
}
bool will_wcp_set_control_mux(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && (!w->config.secure || !w->config.control_mux))) return false;
    w->control_mux_enabled = enabled;
    return true;
}
static unsigned mux_pack_control(const control_t *c, uint8_t *out, unsigned cap,
                                 unsigned *items) {
    const unsigned kind = mux_kind(c->type);
    if (!kind || !c->length) return 0;
    if (kind == 3) {
        /* Zero progress denotes receiver backpressure, not durable feedback.
         * Keep it standalone; a retained tail footer may be retried. */
        if (c->length != 9 || !c->transaction || c->data[0] > WILL_WCP_P2 ||
            !will_wcp_read_le(c->data + 1, 8) || cap < 13) return 0;
        out[0] = (uint8_t)((kind << 2) | c->data[0]);
        will_wcp_write_le(out + 1, c->transaction, 4);
        memcpy(out + 5, c->data + 1, 8);
        ++*items;
        return 13;
    }
    const unsigned n = c->length == 1 ? 1 :
                       c->length % 5 ? 0 : c->length / 5;
    if (!n || n * 5 > cap) return 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *item = c->data + i * 5;
        uint32_t seq = c->length == 1 ? c->transaction :
                       (uint32_t)will_wcp_read_le(item + 1, 4);
        if (item[0] > WILL_WCP_P2 || !seq) return 0;
        out[i * 5] = (uint8_t)((kind << 2) | item[0]);
        will_wcp_write_le(out + i * 5 + 1, seq, 4);
    }
    *items += n;
    return n * 5;
}
static unsigned mux_pack(will_wcp_t *w, const peer_t *p,
                         const will_wcp_header_t *h, bool control_carrier,
                         uint8_t out[PIGGY_MAX], unsigned *queued,
                         unsigned *items) {
    const unsigned skip = control_carrier ? 1 : 0;
    size_t overhead = WILL_WCP_SHORT_HEADER + (h->count > 1 ? 4 : 0) + WILL_WCP_TAG;
    if (p->status.frame_limit < overhead + h->length + 6) return 0;
    size_t available = p->status.frame_limit - overhead - h->length;
    if (h->count > 1) {
        size_t stride_room = (size_t)h->stride - h->length;
        size_t message_room = WILL_WCP_MAX_MESSAGE -
                              ((size_t)h->fragment * h->stride + h->length);
        if (available > stride_room) available = stride_room;
        if (available > message_room) available = message_room;
    }
    if (available > PIGGY_MAX) available = PIGGY_MAX;
    if (available < 6) return 0;
    if (control_carrier) {
        const control_t *head = &w->control[w->control_cursor];
        if (head->sequence != h->sequence || head->dst != h->dst ||
            head->target != h->target_epoch || !mux_kind(head->type) ||
            (head->type == WILL_WCP_WINDOW && head->length == 9 &&
             !will_wcp_read_le(head->data + 1, 8))) return 0;
    }
    unsigned used = 0;
    for (unsigned i = skip; i < w->control_count; ++i) {
        const control_t *c = &w->control[(w->control_cursor + i) % CONTROL_SLOTS];
        if (c->dst != h->dst || c->target != h->target_epoch) break;
        unsigned n = mux_pack_control(c, out + used, (unsigned)available - 1 - used, items);
        if (!n) break; /* do not bypass maintenance, cancellation or other peers */
        used += n;
        ++*queued;
    }
    if (!used) return 0;
    out[used] = (uint8_t)(0x80 | used);
    return used + 1;
}
static void mux_consume(will_wcp_t *w, bool control_carrier, unsigned queued) {
    unsigned skip = control_carrier ? 1 : 0;
    for (unsigned i = skip; i < skip + queued; ++i)
        consume_feedback_stamp(w, &w->control[(w->control_cursor + i) % CONTROL_SLOTS], true);
    if (control_carrier) {
        /* Original base remains at its exact address for net_send_control. */
        for (unsigned i = 1; i + queued < w->control_count; ++i)
            move_control(w, (w->control_cursor + i) % CONTROL_SLOTS,
                         (w->control_cursor + i + queued) % CONTROL_SLOTS);
        if (w->trace)
            for (unsigned i = w->control_count - queued; i < w->control_count; ++i)
                w->trace->control_stamp_valid &=
                    ~(UINT32_C(1) << ((w->control_cursor + i) % CONTROL_SLOTS));
    } else {
        w->control_cursor = (w->control_cursor + queued) % CONTROL_SLOTS;
        w->feedback_overtakes = 0;
    }
    w->control_count -= queued;
}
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
/* An independent short ticket keeps its original protocol type. All
 * children are authenticated exactly as ordinary compact single frames.
 * The outer HMAC additionally binds their order and lengths. */
static bool bundle_type(uint8_t type) {
    switch (type) {
    case WILL_WCP_P2P_ACQUIRE:
    case WILL_WCP_P2P_TAKEN_QUERY:
    case WILL_WCP_P2P_LOCATE:
    case WILL_WCP_P2P_LOCATION:
    case WILL_WCP_P2P_REDIRECT:
    case WILL_WCP_MEM_FETCH:
    case WILL_WCP_MEM_FETCH_RESULT:
    case WILL_WCP_SYNC_OP:
    case WILL_WCP_SYNC_RESULT:
    case WILL_WCP_ECHO:
    case WILL_WCP_ECHO_REPLY:
        return true;
    default: return false;
    }
}
bool will_wcp_set_control_bundle(will_wcp_t *w, bool enabled) {
    if (!w || (enabled && (!w->config.secure || !w->config.control_bundle))) return false;
    w->control_bundle_enabled = enabled;
    return true;
}
static bool bundle_carrier(const will_wcp_header_t *h, const uint8_t *data,
                           const tx_t *tx) {
    if (tx) return tx->reliable && h->fragment + 1 == h->count;
    /* Never make backpressure, discovery or cancellation a data carrier. */
    if (h->type == WILL_WCP_WINDOW)
        return h->length == 9 && will_wcp_read_le(data + 1, 8);
    return h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK;
}
static bool bundle_planned(const net_bundle_plan_t *plan, unsigned slot) {
    for (unsigned i=0;i<plan->count;++i) if (plan->slots[i]==slot) return true;
    return false;
}
enum { TAIL_ROOM=1, TAIL_CANDIDATE, TAIL_GUARD, TAIL_PACKED };
static unsigned bundle_prepare(will_wcp_t *w, peer_t *p,
    const will_wcp_header_t *h, tx_t *primary, unsigned feedback,
    uint8_t *out, net_bundle_plan_t *plan, unsigned *reason) {
    *reason=TAIL_ROOM;
    size_t header = WILL_WCP_SHORT_HEADER + (h->count > 1 ? 4 : 0);
    size_t occupied = h->length + feedback;
    if (p->status.frame_limit < header + WILL_WCP_TAG + occupied) return 0;
    size_t room = p->status.frame_limit - header - WILL_WCP_TAG - occupied;
    if (h->count > 1) {
        size_t stride_room = (size_t)h->stride - occupied;
        size_t message_room = WILL_WCP_MAX_MESSAGE -
                              ((size_t)h->fragment*h->stride + occupied);
        if (room > stride_room) room = stride_room;
        if (room > message_room) room = message_room;
    }
    /* Two bytes per entry prefix, two bytes final total. */
    if (room < WILL_WCP_SHORT_HEADER + WILL_WCP_TAG + 4) return 0;
    *reason=TAIL_GUARD;
    uint32_t seq = p->sequence[WILL_WCP_P0];
    if (primary && !primary->sequence && primary->priority == WILL_WCP_P0) {
        if (seq == UINT32_MAX) return 0;
        ++seq; /* reserve the carrier's already selected sequence */
    }
    const uint64_t now = net_piggy_now(w);
    unsigned used=0;
    for (;plan->count < BUNDLE_CHILDREN;) {
        tx_t *child=NULL;
        unsigned slot=0;
        for (unsigned i=0;i<TX_SLOTS;++i) {
            tx_t *t=w->tx+i;
            if (t==primary || t->dst!=h->dst || t->reserved ||
                t->priority!=WILL_WCP_P0 || t->sequence || bundle_planned(plan,i))
                continue;
            if (!child || t->ticket<child->ticket) { child=t; slot=i; }
        }
        if (!child) {*reason=TAIL_CANDIDATE;break;}
        *reason=TAIL_GUARD;
        if (!child->reliable || child->count!=1 ||
            child->length>BUNDLE_CHILD_MAX || !bundle_type(child->type) ||
            child->busy_until>now || net_tx_expired(w,child,now) ||
            (primary && !primary->sequence && primary->priority==WILL_WCP_P0 &&
             child->ticket < primary->ticket) || seq == UINT32_MAX) break;
        /* Do not jump across an old reliable sequence's 64-frame history.
         * A current live retry remains a normal independently scheduled send. */
        bool blocked=false;
        for (unsigned i=0;i<TX_SLOTS;++i) {
            const tx_t *old=w->tx+i;
            if (old->dst!=h->dst || old->reserved || !old->reliable ||
                old->priority!=WILL_WCP_P0 || !old->sequence) continue;
            /* The carrier itself may be a retry of the oldest live P0
             * sequence. Keep it in the replay-window bound too. */
            if (seq-old->sequence>=63 ||
                (old!=primary && old->ticket<child->ticket && old->count==1 &&
                 old->deadline[0]<=now && old->busy_until<=now)) {
                blocked=true;break;
            }
        }
        if (blocked) break;
        unsigned wire_len = WILL_WCP_SHORT_HEADER + WILL_WCP_TAG + child->length;
        if (used + wire_len + 4 > room) {*reason=TAIL_ROOM;break;}
        will_wcp_header_t f={
            .type=child->type,.flags=WILL_WCP_AUTH|WILL_WCP_RELIABLE|WILL_WCP_P0,
            .src=w->config.local_id,.dst=h->dst,.count=1,.length=child->length,
            .sequence=seq+1,.transaction=child->transaction,
            .epoch=w->config.epoch,.target_epoch=p->status.epoch};
        uint8_t canonical[WILL_WCP_HEADER+BUNDLE_CHILD_MAX+WILL_WCP_TAG],tag[32];
        if (!will_wcp_encode_compact_header(canonical,sizeof canonical,&f)) break;
        if (f.length) memcpy(canonical+WILL_WCP_HEADER,child->data,f.length);
        size_t signed_len=WILL_WCP_HEADER+f.length;
        if (!w->config.transport.hmac(w->config.transport.ctx,p->key,sizeof p->key,
                                      canonical,signed_len,tag)) break;
        memcpy(canonical+signed_len,tag,WILL_WCP_TAG);
        if (will_wcp_compact(canonical,signed_len+WILL_WCP_TAG,&f)!=wire_len) break;
        will_wcp_write_le(out+used,wire_len,2);
        memcpy(out+used+2,canonical,wire_len);
        used+=wire_len+2;
        if (!plan->count) plan->first_sequence=f.sequence;
        plan->slots[plan->count++]=(uint8_t)slot;
        ++seq;
    }
    if (!used) return 0;
    *reason=TAIL_PACKED;
    will_wcp_write_le(out+used,used,2);
    return used+2;
}
void net_bundle_commit(will_wcp_t *w, peer_t *p, const net_bundle_plan_t *plan) {
    /* Only the single owner reaches here, after send accepted the bytes.
     * No child may disappear or change between construction and commit.
     * Match the ordinary first attempt for a single reliable packet. */
    for (unsigned i=0;i<plan->count;++i) {
        tx_t *t=w->tx+plan->slots[i];
        t->sequence=plan->first_sequence+i;
        p->sequence[WILL_WCP_P0]=t->sequence;
        t->first_sent=w->now;
        uint64_t wait=w->now-t->enqueued;
        w->stats.queue_wait_ms[WILL_WCP_P0]+=wait;
        if (wait>w->stats.queue_max_wait_ms[WILL_WCP_P0])
            w->stats.queue_max_wait_ms[WILL_WCP_P0]=wait;
        uint64_t delay=p->rto?p->rto:w->config.retry_ms;
        if (w->adaptive && delay>500) delay=500;
        t->busy_until=0;
        t->attempts[0]=1;
        t->deadline[0]=w->now+delay;
        t->sent=1;
    }
}
will_wcp_status_t net_emit_tx(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data, tx_t *tx, net_bundle_plan_t *plan_out) {
    if (plan_out) *plan_out=(net_bundle_plan_t){0};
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
    unsigned mux_queued = 0, mux_items = 0;
    bool control_carrier = !tx && mux_kind(h->type);
    const bool tail = tx && tx->reliable && h->fragment + 1 == h->count;
    if (compact && tail && tx->piggy_size) {
        /* Retain exact footer on the same fragment retry; disabling
         * outbound multiplexing never disables negotiated receive. */
        bool mixed = tx->piggy[tx->piggy_size - 1] >= 0x85;
        if (mixed ? peer->status.control_mux : peer->status.piggyback) {
            extra_size = tx->piggy_size;
            memcpy(extra, tx->piggy, extra_size);
        }
    } else if (compact && (control_carrier || tail) && w->config.secure &&
               w->control_mux_enabled && peer->status.control_mux && w->control_count) {
        extra_size = mux_pack(w, peer, h, control_carrier, extra, &mux_queued, &mux_items);
    }
    if (!extra_size && compact && tx && peer->status.piggyback && w->config.piggyback) {
        if (net_piggy_candidate(w, tx)) {
            extra_size = pack_feedback(w->control + w->control_cursor, extra);
            fresh = true;
        }
    }
    net_bundle_plan_t plan={0};
    unsigned bundle_size=0, tail_reason=0;
    const bool track_tail=compact && w->control_bundle_enabled &&
        peer->status.control_bundle && tail && h->count>1;
    /* With only the primary in P0 there cannot be any child. */
    bool bundle_skip=false;
    if (compact && w->control_bundle_enabled && peer->status.control_bundle &&
        bundle_carrier(h,data,tx) && (track_tail || w->stats.queue_depth[WILL_WCP_P0])) {
        if(track_tail && !w->stats.queue_depth[WILL_WCP_P0]) tail_reason=TAIL_CANDIDATE;
        else if(w->single_fast && tx && tx->priority==WILL_WCP_P0 &&
                w->stats.queue_depth[WILL_WCP_P0]==1) {
            bundle_skip=true;
            if(track_tail)tail_reason=TAIL_CANDIDATE;
        } else {
            bundle_size=bundle_prepare(w,peer,h,tx,extra_size,
                frame+WILL_WCP_HEADER+business_length+extra_size,&plan,&tail_reason);
        }
    }
    /* If sealing crossed any child's absolute deadline, send the original
     * carrier immediately without children. Its own deadline is independent. */
seal_carrier:
    ;
    will_wcp_header_t wire = *h;
    if (bundle_size) {
        wire.flags |= WILL_WCP_BUNDLE;
        wire.length += bundle_size;
    }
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
    /* Check expiry before compacting the canonical bytes, since the
     * fallback reseals the original carrier in place. */
    if (w->config.transport.deadline_now_ms) {
        uint64_t now=w->config.transport.deadline_now_ms(w->config.transport.ctx);
        if (tx && net_tx_expired(w,tx,now)) return WILL_WCP_TIMEOUT;
        for (unsigned i=0;i<plan.count;++i)
            if (net_tx_expired(w,w->tx+plan.slots[i],now)) {
                plan.count=0;bundle_size=0;
                goto seal_carrier;
            }
    }
    if (compact)
        length = will_wcp_compact(frame, length, &wire);
    if (length > w->frame_limit)
        return WILL_WCP_INVALID;
    if (w->config.transport.deadline_now_ms) {
        uint64_t now=w->config.transport.deadline_now_ms(w->config.transport.ctx);
        if (tx && net_tx_expired(w,tx,now)) return WILL_WCP_TIMEOUT;
        for (unsigned i=0;i<plan.count;++i)
            if (net_tx_expired(w,w->tx+plan.slots[i],now)) {
                plan.count=0;bundle_size=0;
                goto seal_carrier;
            }
    }
    will_wcp_status_t result = w->config.transport.send(
        w->config.transport.ctx, peer->config.mac, frame, length);
    if (result == WILL_WCP_OK) {
        if(bundle_skip){
            ++w->stats.single_fast_bundle_skip;
            WFT_EVENT(WFT_BUNDLE_SKIP,h->type,h->dst,h->fragment,h->transaction,h->sequence,1);
        }
        if (track_tail) {
            ++w->stats.tail_trials;
            if (plan.count) ++w->stats.tail_packed;
            else if (tail_reason==TAIL_ROOM) ++w->stats.tail_no_room;
            else if (tail_reason==TAIL_CANDIDATE) ++w->stats.tail_no_candidate;
            else ++w->stats.tail_guarded;
        }
        if (plan.count) {
#ifdef WILL_FLOW_TRACE
            /* One physical accepted carrier; the following child observations
             * are logical submissions, never extra SDK frames. */
            WFT_EVENT(WFT_BUNDLE_TX,h->type,h->dst,(h->fragment&63)|((h->flags&3)<<6),
                      h->transaction,h->sequence,plan.count);
            for(unsigned bi=0;bi<plan.count;++bi){
                const tx_t *child=w->tx+plan.slots[bi];
                WFT_EVENT(WFT_BUNDLE_CHILD,child->type,child->dst,0,child->transaction,
                          plan.first_sequence+bi,h->sequence);
            }
#endif
            ++w->stats.bundle_tx;
            if (h->count>1) ++w->stats.bundle_tail_tx;
            w->stats.bundle_items_tx+=plan.count;
            if (plan_out) *plan_out=plan;
            else net_bundle_commit(w,peer,&plan);
        }
        if (mux_queued) {
            if (tx) {
                memcpy(tx->piggy, extra, extra_size);
                tx->piggy_size = extra_size;
                ++w->stats.mux_tail_tx;
            } else ++w->stats.mux_control_tx;
            w->stats.mux_items_tx += mux_items;
            mux_consume(w, control_carrier, mux_queued);
        } else if (fresh) {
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

static bool mux_base_valid(const will_wcp_header_t *h, const uint8_t *data,
                           unsigned length) {
    unsigned kind = mux_kind(h->type);
    if (!kind) return true;
    if (kind == 3) return length == 9 && data[0] <= WILL_WCP_P2 &&
                          h->transaction && will_wcp_read_le(data + 1, 8);
    if (length == 1) return data[0] <= WILL_WCP_P2 && h->transaction;
    if (length < 10 || length > 25 || length % 5 ||
        h->transaction != will_wcp_read_le(data + 1, 4)) return false;
    for (unsigned pos = 0; pos < length; pos += 5) {
        if (data[pos] > WILL_WCP_P2 || !will_wcp_read_le(data + pos + 1, 4)) return false;
        for (unsigned j = 0; j < pos; j += 5)
            if (!memcmp(data + j, data + pos, 5)) return false;
    }
    return true;
}
static bool unpack_mux(will_wcp_t *w, peer_t *p, will_wcp_header_t *h,
                       const uint8_t *data, unsigned tag, bool *base_delivered) {
    if (!w->config.control_mux || !p->status.control_mux || tag > 0x99) return false;
    unsigned size = (tag & 0x7f) + 1;
    if (size > h->length || (h->count > 1 && size == h->length)) return false;
    unsigned business = h->length - size;
    if (!mux_base_valid(h, data, business)) return false;
    const uint8_t *extra = data + business;
    unsigned items = 0;
    for (unsigned pos = 0; pos < size - 1;) {
        unsigned kind = extra[pos] >> 2;
        unsigned record = kind == 3 ? 13 : 5;
        if (kind < 1 || kind > 3 || (extra[pos] & 3) > WILL_WCP_P2 ||
            record > size - 1 - pos || !will_wcp_read_le(extra + pos + 1, 4) ||
            (kind == 3 && !will_wcp_read_le(extra + pos + 5, 8)))
            return false;
        pos += record;
        ++items;
    }
    /* Entire footer and base validated before any ticket callback. Process
     * base feedback first and preserve queued record order. */
    h->length = (uint16_t)business;
    h->flags &= ~WILL_WCP_PIGGYBACK;
    if (mux_kind(h->type)) {
        net_handle_reply(w, h, data);
        *base_delivered = true;
    }
    will_wcp_header_t f = *h;
    f.flags = WILL_WCP_AUTH;
    for (unsigned pos = 0; pos < size - 1;) {
        unsigned kind = extra[pos] >> 2;
        unsigned record = kind == 3 ? 13 : 5;
        f.type = kind == 1 ? WILL_WCP_ACK : kind == 2 ? WILL_WCP_NACK : WILL_WCP_WINDOW;
        f.transaction = will_wcp_read_le(extra + pos + 1, 4);
        f.length = kind == 3 ? 9 : 1;
        uint8_t payload[9] = {extra[pos] & 3};
        if (kind == 3) memcpy(payload + 1, extra + pos + 5, 8);
        net_handle_reply(w, &f, payload);
        pos += record;
    }
    ++w->stats.mux_rx;
    w->stats.mux_items_rx += items;
    return true;
}
static bool unpack_feedback(will_wcp_t *w, peer_t *p, will_wcp_header_t *h,
                            const uint8_t *data, bool *base_delivered) {
    if (!w->config.secure || !h->length) return false;
    unsigned tag = data[h->length - 1];
    if (tag >= 0x85) return unpack_mux(w, p, h, data, tag, base_delivered);
    if (!w->config.piggyback || !p->status.piggyback ||
        h->count != 1 || h->type <= WILL_WCP_TIME) return false;
    unsigned n = tag == 0x81 ? 1u : tag;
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

typedef struct {
    will_wcp_header_t h;
    const uint8_t *data;
} bundle_item_t;
typedef struct {
    bundle_item_t item[BUNDLE_CHILDREN];
    unsigned count;
} bundle_rx_t;

/* All structure and every original child HMAC are validated before any
 * carrier feedback or application dispatch. No recursive packet parser,
 * no child extensions and no second copy of the child payload lifetime. */
static bool bundle_validate(will_wcp_t *w, peer_t *p, will_wcp_header_t *h,
                            const uint8_t *data, bundle_rx_t *bundle) {
    if (!w->config.secure || !w->config.control_bundle || !p->status.control_bundle ||
        h->length < WILL_WCP_SHORT_HEADER + WILL_WCP_TAG + 4) return false;
    unsigned n=will_wcp_read_le(data+h->length-2,2);
    if (n > (unsigned)h->length-2 || !n) return false;
    unsigned business=h->length-2-n;
    if (h->count>1 && !business) return false;
    if (!(h->flags & WILL_WCP_PIGGYBACK) && !mux_base_valid(h,data,business)) return false;
    const uint8_t *extra=data+business;
    unsigned pos=0;
    while (pos<n) {
        if (bundle->count>=BUNDLE_CHILDREN || n-pos<2) return false;
        unsigned len=will_wcp_read_le(extra+pos,2);pos+=2;
        if (!len || len>n-pos || len>WILL_WCP_SHORT_HEADER+WILL_WCP_TAG+BUNDLE_CHILD_MAX)
            return false;
        will_wcp_header_t f;
        size_t header;
        if (!will_wcp_inspect(extra+pos,len,&f,&header) ||
            header!=WILL_WCP_SHORT_HEADER || f.count!=1 ||
            f.flags!=(WILL_WCP_AUTH|WILL_WCP_RELIABLE|WILL_WCP_P0) ||
            f.src!=h->src || f.dst!=h->dst || !bundle_type(f.type) ||
            f.length>BUNDLE_CHILD_MAX) return false;
        if ((h->type>WILL_WCP_TIME && (h->flags&3)==WILL_WCP_P0 &&
             f.sequence<=h->sequence) ||
            (bundle->count && (bundle->item[bundle->count-1].h.sequence==UINT32_MAX ||
             f.sequence!=bundle->item[bundle->count-1].h.sequence+1))) return false;
        f.epoch=h->epoch;
        f.target_epoch=h->target_epoch;
        uint8_t canonical[WILL_WCP_HEADER+BUNDLE_CHILD_MAX],tag[32],diff=0;
        if (!will_wcp_encode_compact_header(canonical,sizeof canonical,&f)) return false;
        const uint8_t *body=extra+pos+header;
        if (f.length) memcpy(canonical+WILL_WCP_HEADER,body,f.length);
        if (!w->config.transport.hmac(w->config.transport.ctx,p->key,sizeof p->key,
                  canonical,WILL_WCP_HEADER+f.length,tag)) {
            ++w->stats.auth_failed;return false;
        }
        for (unsigned i=0;i<WILL_WCP_TAG;++i) diff|=tag[i]^body[f.length+i];
        if (diff) {++w->stats.auth_failed;return false;}
        bundle->item[bundle->count++]=(bundle_item_t){.h=f,.data=body};
        pos+=len;
    }
    if (!bundle->count) return false;
    h->length=(uint16_t)business;
    h->flags &= ~WILL_WCP_BUNDLE;
    return true;
}
static void dispatch_bundle(will_wcp_t *w, peer_t *p, const bundle_rx_t *bundle,
                            const will_wcp_header_t *carrier) {
    if (!bundle->count) return;
    /* All child tags were checked by bundle_validate; per-child session
     * fencing still applies before its logical application dispatch. */
    WFT_EVENT(WFT_BUNDLE_RX,carrier->type,carrier->src,(carrier->fragment&63)|((carrier->flags&3)<<6),
              carrier->transaction,carrier->sequence,bundle->count);
    (void)carrier;
    ++w->stats.bundle_rx;
    for (unsigned i=0;i<bundle->count;++i) {
        const bundle_item_t *item=&bundle->item[i];
        const will_wcp_header_t *h=&item->h;
        /* As for an ordinary independent frame, an ended session cannot
         * deliver queued old work. A duplicated carrier invokes replay. */
        if (!p->status.online || p->status.epoch!=h->epoch ||
            h->target_epoch!=w->config.epoch) break;
        if (h->sequence>p->liveness_rx[WILL_WCP_P0]) {
            p->liveness_rx[WILL_WCP_P0]=h->sequence;
            p->last_rx=w->now;p->has_last_rx=true;
        }
        ++w->stats.bundle_items_rx;
        WFT_EVENT(WFT_BUNDLE_CHILD,h->type,h->src,1,h->transaction,h->sequence,carrier->sequence);
        net_application(w,p,h,item->data,true);
    }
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
    /* Wire RX inspection is distinct from successful auth/target checks.
     * Only report authenticated frames, never unauthenticated host traffic. */
    if(w->config.secure){
        WFT_EVENT(WFT_RX_AUTH,h.type,h.src,(h.fragment&63)|((h.flags&3)<<6),
                  h.transaction,h.sequence,wire_length);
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
            uint8_t reply[4];
            bool extended = (h.transaction >> 16) == 0x5743 &&
                            (uint16_t)h.transaction > 250 && w->frame_limit > 250;
            bool piggy = extended && w->config.secure && w->config.piggyback &&
                         (h.transaction & PIGGY_CAP);
            bool p2p_ack = extended && w->config.secure && (h.transaction & P2P_ACK_CAP);
            bool taken = p2p_ack && w->config.p2p_taken_ack && (h.transaction & P2P_TAKEN_CAP);
            bool multi_fragment = extended && w->config.secure && w->config.multi_fragment &&
                                  (h.transaction & MULTIFRAG_CAP);
            bool mux = extended && w->config.secure && w->config.control_mux &&
                (h.transaction & CONTROL_MUX_CAP);
            will_wcp_write_le(reply, w->frame_limit | (piggy ? PIGGY_CAP : 0) |
                              (mux ? CONTROL_MUX_CAP : 0) |
                              (p2p_ack ? P2P_ACK_CAP : 0) |
                              (taken ? P2P_TAKEN_CAP : 0) |
                              (multi_fragment ? MULTIFRAG_CAP : 0), 2);
            bool bundle = extended && w->config.secure && w->config.control_bundle &&
                          ((h.transaction & 0x07ffu) == BUNDLE_OFFER);
            if (bundle) will_wcp_write_le(reply + 2, BUNDLE_EXT_V1, 2);
            net_control(w, h.src, WILL_WCP_JOIN_REPLY, h.epoch, h.sequence,
                        reply, bundle ? 4 : extended ? 2 : 0);
        }
        return;
    }
    if (h.type == WILL_WCP_JOIN_REPLY) {
        if ((h.length && h.length != 2 && h.length != 4) ||
            !p->challenge || p->challenge != h.transaction || h.epoch < p->status.epoch)
            return;
        bool bundle = h.length == 4;
        if (bundle && (!w->config.secure || !w->config.control_bundle ||
            will_wcp_read_le(data + 2, 2) != BUNDLE_EXT_V1)) return;
        size_t remote = h.length ? will_wcp_read_le(data, 2) : 250;
        bool piggy = (remote & PIGGY_CAP) != 0;
        bool p2p_ack = (remote & P2P_ACK_CAP) != 0;
        bool taken = (remote & P2P_TAKEN_CAP) != 0;
        bool multi_fragment = (remote & MULTIFRAG_CAP) != 0;
        bool mux = (remote & CONTROL_MUX_CAP) != 0;
        remote &= ~((size_t)(PIGGY_CAP | P2P_ACK_CAP | P2P_TAKEN_CAP | MULTIFRAG_CAP | CONTROL_MUX_CAP));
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
        p->status.control_mux = mux && w->config.secure && w->config.control_mux &&
                                p->status.compact;
        p->status.control_bundle = bundle && p->status.compact;
        p->p2p_ack = p2p_ack && w->config.secure && p->status.compact;
        p->p2p_taken_ack = taken && p->p2p_ack && w->config.p2p_taken_ack;
        p->multi_fragment = multi_fragment && w->config.secure && w->config.multi_fragment &&
                            p->status.compact;
        p->status.online = true;
        p->last_rx=w->now; p->has_last_rx=true;
        p->status.seen_ms = w->now;
        return;
    }
    if (!p->status.online || p->status.epoch != h.epoch) {
        ++w->stats.invalid;
        return;
    }
    bundle_rx_t bundle;
    bundle.count=0;
    if (h.flags & WILL_WCP_BUNDLE) {
        uint64_t auth_before=w->stats.auth_failed;
        if (!compact || !bundle_validate(w,p,&h,data,&bundle)) {
            if (auth_before==w->stats.auth_failed) ++w->stats.invalid;
            return;
        }
    }
    bool base_delivered = false;
    if ((h.flags & WILL_WCP_PIGGYBACK) &&
        (!compact || !unpack_feedback(w, p, &h, data, &base_delivered))) {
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
        if (!base_delivered) net_handle_reply(w, &h, data);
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
    dispatch_bundle(w,p,&bundle,&h);
}
