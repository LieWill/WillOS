#include "willos/short_trace.h"
#include "willos/flow_trace.h"
#include "net_internal.h"

static bool slot_open(const will_wcp_t *w) {
    if (!w->config.timeslots)
        return true;
    int64_t time = (int64_t)w->now;
    if (w->config.time_reference != w->config.local_id) {
        const peer_t *ref = &w->peers[w->config.time_reference];
        if (!ref->status.clock_valid)
            return true;
        time += ref->status.offset_ms;
    }
    return time < 0 ||
           ((uint64_t)time / w->config.slot_ms) % w->config.slot_count ==
               (unsigned)w->config.local_id - 1;
}

/* A terminal ACK can be delayed or lost after a complete burst. Probe one
 * highest outstanding fragment once, only while all first attempts were
 * clean and no explicit hole has been reported. Enough budget must remain
 * to resume the original retransmissions even if the probe is lost. */
static int terminal_probe(const will_wcp_t *w, const tx_t *tx) {
    if (!tx->multi_active || tx->multi_tainted || tx->multi_probe_used ||
        !w->peers[tx->dst].status.compact || tx->count > 6 ||
        tx->sent != full(tx->count))
        return -1;
    uint64_t missing=full(tx->count)&~tx->acknowledged;
    if (!missing || (tx->fast & missing))
        return -1;
    unsigned base=net_multi_rto(&w->peers[tx->dst],tx->count);
    uint64_t limit=tx->first_sent+1500;
    if(tx->expires&&tx->expires<limit)limit=tx->expires;
    if(w->now>=limit||limit-w->now<=2u*base+20u)
        return -1;
    for(int f=(int)tx->count-1;f>=0;--f)
        if(missing&bit((unsigned)f))
            return tx->attempts[f]==1&&w->now>=tx->deadline[f]?f:-1;
    return -1;
}

bool net_tx_multifrag(const will_wcp_t *w, const tx_t *tx) {
    return tx->count > 1 && w->multifrag_enabled &&
           will_wcp_peer_multifrag(w,tx->dst);
}

/* Admit at most two active large tickets. A queued ticket cannot leapfrog
 * older queued ones just because the latter uses a different priority.
 * Existing reliable sequence-window safety applies to every ticket. */
bool will_wcp_set_single_fast(will_wcp_t *w,bool enabled){
    if(!w)return false;
    w->single_fast=enabled;
    return true;
}
static bool tx_admission(const will_wcp_t *w, const tx_t *tx,
                         unsigned *other_pending, bool *bidi_defer) {
    if(net_single_fast(w)){
        *other_pending=0;
        *bidi_defer=false;
        return true;
    }
    const bool multi = net_tx_multifrag(w,tx);
    const bool bidi = multi && w->multifrag_policy == WILL_WCP_MULTIFRAG_BIDI;
    const bool burst = multi && (w->multifrag_policy == WILL_WCP_MULTIFRAG_BURST ||
                                w->multifrag_policy == WILL_WCP_MULTIFRAG_ADAPTIVE);
    const bool adaptive = multi && w->multifrag_policy == WILL_WCP_MULTIFRAG_ADAPTIVE;
    bool fresh_burst_pending = false, short_ready = false, requested_rx = false;
    *bidi_defer = false;
    unsigned active = 0, older = 0;
    *other_pending = 0;
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        const tx_t *other = w->tx + i;
        if (other == tx || other->reserved || other->dst != tx->dst) continue;
        if (!tx->sequence && other->reliable &&
            other->priority == tx->priority && other->sequence &&
            w->peers[tx->dst].sequence[tx->priority] - other->sequence >= 63)
            return false;
        if (bidi && !tx->sequence && other->count == 1 &&
            (other->type == WILL_WCP_P2P_ACQUIRE || other->type == WILL_WCP_PAGE_REQ ||
             other->type == WILL_WCP_CODE_REQ))
            requested_rx = true;
        if ((adaptive || bidi) && !tx->sequence && tx->priority != WILL_WCP_P0 &&
            other->count == 1 && other->priority == WILL_WCP_P0 &&
            other->busy_until <= w->now &&
            (!other->sequence || (!(other->acknowledged & 1) &&
                other->deadline[0] <= w->now)))
            short_ready = true;
        if (tx->count <= 1 || other->count <= 1) continue;
        if (!multi) {
            if (other->ticket < tx->ticket) return false;
            continue;
        }
        if (other->sequence) {
            ++active;
            if (burst && !tx->sequence &&
                (other->sent != full(other->count) || other->busy_until > w->now))
                fresh_burst_pending = true;
            uint64_t outstanding = other->sent & ~other->acknowledged;
            while (outstanding) {
                outstanding &= outstanding - 1;
                ++*other_pending;
            }
        } else if (other->ticket < tx->ticket) ++older;
    }
    /* An already admitted transfer is never withdrawn or stalled by a
     * later loss/pressure observation. Only fresh admissions are limited. */
    if (!multi || tx->sequence) return true;
    if (active + older >= RX_SLOTS) return false;
    if (bidi && active) {
        /* Real local evidence, not a timer or inferred airtime. Incoming
         * fragmented traffic, pending typed pull, and its exact queued
         * feedback all indicate a competing receive direction. Limit only
         * the prospective second TX; admitted messages retain independent
         * progress and their original retry/deadline contract. */
        bool inbound = requested_rx || short_ready ||
                       w->peers[tx->dst].multifrag_backoff;
        for (unsigned i = 0; i < RX_SLOTS && !inbound; ++i)
            inbound = w->rx[i].header.src == tx->dst;
        for (unsigned i = 0; i < w->control_count && !inbound; ++i) {
            const control_t *c = &w->control[(w->control_cursor+i)%CONTROL_SLOTS];
            inbound = c->dst == tx->dst && c->target == w->peers[tx->dst].status.epoch &&
                      (c->type == WILL_WCP_ACK || c->type == WILL_WCP_NACK ||
                       c->type == WILL_WCP_WINDOW);
        }
        if (inbound) {
            *bidi_defer = true;
            return false;
        }
    }
    if (!burst) return true;
    if (!active) return !older;
    if (fresh_burst_pending) return false;
    if (adaptive && (w->peers[tx->dst].multifrag_backoff || short_ready ||
                     *other_pending + tx->count > 6u))
        return false;
    return true;
}

bool net_tx_admissible(const will_wcp_t *w, const tx_t *tx, unsigned *other_pending) {
    bool defer;
    return tx_admission(w,tx,other_pending,&defer);
}

static int eligible(will_wcp_t *w, tx_t *tx, unsigned other_pending) {
    if (tx->busy_until > w->now)
        return -1;
    if (tx->multi_active) {
        /* Explicit reported holes precede speculative timer retries. */
        for(unsigned f=0;f<tx->count;++f)
            if((tx->sent&bit(f))&&!(tx->acknowledged&bit(f))&&
                (tx->fast&bit(f))&&tx->attempts[f]==1&&w->now>=tx->deadline[f])
                return (int)f;
        int probe=terminal_probe(w,tx);
        if(probe>=0)return probe;
    }
    unsigned pending = other_pending;
    for (unsigned f = 0; f < tx->count; ++f) {
        if (tx->acknowledged & bit(f))
            continue;
        if ((tx->sent & bit(f)) && w->now >= tx->deadline[f])
            return (int)f;
        if (tx->sent & bit(f))
            ++pending;
    }
    unsigned window = w->peers[tx->dst].status.compact ? 6 : WINDOW;
    if (pending >= window)
        return -1;
    for (unsigned f = 0; f < tx->count; ++f)
        if (!(tx->sent & bit(f)))
            return (int)f;
    return -1;
}

/* A short, independently useful business response/request. Keep acquisition
 * and ordinary maintenance on the normal weighted lane; completion receipts
 * are urgent because they release a frozen source. */
static bool qos_short(const tx_t *t){
    return t->count==1 && t->priority==WILL_WCP_P0 &&
           (t->type==WILL_WCP_SYNC_OP || t->type==WILL_WCP_SYNC_RESULT ||
            t->type==WILL_WCP_P2P_TAKEN || t->type==WILL_WCP_P2P_TAKEN_QUERY ||
            t->type==WILL_WCP_P2P_RETIRE);
}
static bool short_ready(will_wcp_t *w,bool business_only,bool age,bool sync_only){
    if(!w->stats.queue_depth[WILL_WCP_P0])return false;
    for(unsigned i=0;i<TX_SLOTS;++i){
        tx_t *t=w->tx+i;unsigned pending;bool defer;
        if(!t->dst || t->reserved || t->count!=1 || t->priority!=WILL_WCP_P0 ||
           (business_only && !qos_short(t)) ||
           (sync_only && t->type!=WILL_WCP_SYNC_OP && t->type!=WILL_WCP_SYNC_RESULT) ||
           (age && (w->now<t->enqueued || w->now-t->enqueued<4)))continue;
        if(tx_admission(w,t,&pending,&defer) && eligible(w,t,pending)>=0)
            return true;
    }
    return false;
}
/* Background custody cleanup cannot compete with a waiting short RPC.
 * A submitted ACQUIRE waiting for its implicit ACK/data is the sole
 * exception; a fresh request, timeout or explicit hole blocks cleanup. */
bool will_wcp_background_control_ready(const will_wcp_t *w){
    if(!w || !w->running || w->control_count)return false;
    if(!w->stats.queue_depth[WILL_WCP_P0])return true;
    for(unsigned i=0;i<TX_SLOTS;++i){
        const tx_t *t=w->tx+i;
        if(!t->dst || t->priority!=WILL_WCP_P0)continue;
        if(t->reserved || t->type!=WILL_WCP_P2P_ACQUIRE || t->count!=1 ||
           !t->sequence || !(t->sent&1) || (t->fast&1) ||
           w->now>=t->deadline[0] ||
           (t->expires && w->now>=t->expires))return false;
    }
    return true;
}
static bool qos_fresh_second(const will_wcp_t *w,const tx_t *t){
    if(t->sequence || t->count<=1)return false;
    for(unsigned i=0;i<TX_SLOTS;++i){
        const tx_t *o=w->tx+i;
        if(o!=t && !o->reserved && o->dst==t->dst && o->count>1 && o->sequence)
            return true;
    }
    return false;
}
static unsigned qos_peer_distance(const will_wcp_t *w,const tx_t *t){
    unsigned last=w->peer_turn[t->priority];
    return (t->dst+WILL_WCP_MAX_NODES-last-1)%WILL_WCP_MAX_NODES;
}
bool will_wcp_set_peer_fairness(will_wcp_t *w,bool enabled){
    if(!w)return false;
    w->peer_fairness=enabled;
    memset(w->peer_turn,0,sizeof(w->peer_turn));
    return true;
}
static net_send_step_t send_application(will_wcp_t *w, bool piggy_only) {
    static const uint8_t weights[] = {0, 1, 0, 2, 0, 1, 0};
    bool open = slot_open(w);
    bool qos_boost=w->peer_fairness && !piggy_only && !w->guard_cooldown &&
                   short_ready(w,true,true,false);
    bool urgent = qos_boost;
    if (w->config.control_guard_ms && !w->guard_cooldown &&
        w->stats.queue_depth[WILL_WCP_P0]) {
        for (unsigned i = 0; i < TX_SLOTS; ++i) {
            const tx_t *t = &w->tx[i];
            if (t->dst && !t->reserved && t->priority == WILL_WCP_P0 &&
                !t->sequence && w->now >= t->enqueued &&
                w->now - t->enqueued >= w->config.control_guard_ms) {
                urgent = true;
                break;
            }
        }
    }
    /* An extra P0 turn is allowed only once per two regular non-BUSY
     * weighted send attempts. Never advance the weighted cursor for the extra
     * turn: P1/P2 retain recurring service rather than starving. */
    for (unsigned count = 0; count < sizeof(weights) + (urgent ? 1u : 0u); ++count) {
        bool boost = urgent && count == 0;
        unsigned turn = w->turn;
        unsigned lane = boost ? WILL_WCP_P0 : weights[turn];
        if (!boost) w->turn = (turn + 1) % sizeof(weights);
        if (net_credit_defer(w, lane ? 1 : 0))
            continue;
        if (!w->stats.queue_depth[lane])
            continue;
        tx_t *best = NULL;
        int fragment = -1;
        unsigned best_other_pending = 0;
        bool displaced_fresh=false;
        for (unsigned i = 0; i < TX_SLOTS; ++i) {
            tx_t *tx = &w->tx[i];
            if (!tx->dst || tx->reserved || tx->priority != lane ||
                (piggy_only && !net_piggy_candidate(w, tx)) ||
                (boost && (qos_boost ? (!qos_short(tx) || w->now<tx->enqueued ||
                         w->now-tx->enqueued<4) :
                    (tx->sequence || w->now < tx->enqueued ||
                     w->now - tx->enqueued < w->config.control_guard_ms))))
                continue;
            if (lane && !open) {
                ++w->stats.slot_deferred;
                break;
            }
            bool alternate = false;
            if (best && best->dst == tx->dst && net_tx_multifrag(w,tx) &&
                (w->multifrag_policy == WILL_WCP_MULTIFRAG_INTERLEAVE ||
                 w->multifrag_policy == WILL_WCP_MULTIFRAG_BIDI) &&
                best->count > 1) {
                uint32_t last = w->peers[tx->dst].multifrag_last_ticket;
                if (tx->ticket == last && best->ticket != last) continue;
                alternate = best->ticket == last && tx->ticket != last;
            }
            /* Different ready peers take turns; a fresh second ticket is
             * ranked behind a competing ready peer, but allowed when idle.
             * No active ticket is forbidden and same-peer sequence/fragment
             * semantics remain under tx_admission/eligible. */
            bool qos_deferred=false;
            if(best && w->peer_fairness && best->dst!=tx->dst && !piggy_only){
                bool second=qos_fresh_second(w,tx), old_second=qos_fresh_second(w,best);
                if(second && !old_second){displaced_fresh=true;continue;}
                if(!second && old_second){alternate=true;qos_deferred=true;}
                else {
                    if(qos_peer_distance(w,tx)>qos_peer_distance(w,best))continue;
                    alternate=true;
                }
            }
            if (best && !alternate && tx->ticket > best->ticket) continue;
            unsigned other_pending;
            bool bidi_defer;
            int ready = tx_admission(w,tx,&other_pending,&bidi_defer) ?
                eligible(w,tx,other_pending) : -1;
            if (bidi_defer && !tx->multifrag_bidi_deferred) {
                tx->multifrag_bidi_deferred = true;
                ++w->stats.multifrag_bidi_defers;
            }
            if (ready >= 0) {
                if(qos_deferred)displaced_fresh=true;
                best = tx;
                fragment = ready;
                best_other_pending = other_pending;
            }
        }
        if (!best)
            continue;
        tx_t *tx = best;
        if ((!w->adaptive && tx->attempts[fragment] == ATTEMPTS) ||
            (w->adaptive && tx->attempts[fragment] && w->now - tx->first_sent >= 1500) ||
            (!tx->sequence && w->peers[tx->dst].sequence[lane] == UINT32_MAX)) {
            net_finish(w, tx, WILL_WCP_TIMEOUT);
            return NET_SEND_PROGRESS;
        }
        peer_t *p = &w->peers[tx->dst];
        /* A newer sequence only supersedes a partial assembly in its own
         * lane. Repeat the previous CANCEL once when switching lanes. */
        if (tx->count > 1 && p->cancelled_sequence &&
            (p->multi_fragment ? !tx->sequence : p->cancelled_lane != lane)) {
            if (net_control(w, tx->dst, WILL_WCP_CANCEL, p->status.epoch,
                            p->cancelled_sequence, &p->cancelled_lane, 1)) {
                p->cancelled_sequence = p->cancelled_second_sequence;
                p->cancelled_lane = p->cancelled_second_lane;
                p->cancelled_second_sequence = 0;
                net_send_step_t step = net_send_control(w);
                if (step == NET_SEND_BUSY) w->turn = turn;
                return step;
            }
            if (p->multi_fragment) return NET_SEND_NONE;
        }
        size_t offset = (size_t)fragment * tx->stride,
               length = tx->length - offset;
        if (tx->stride && length > tx->stride)
            length = tx->stride;
        will_wcp_header_t h = {
            .type = tx->type,
            .flags = lane | (tx->reliable ? WILL_WCP_RELIABLE : 0),
            .target_epoch = p->status.epoch,
            .sequence = tx->sequence ? tx->sequence : p->sequence[lane] + 1,
            .transaction = tx->transaction,
            .fragment = fragment,
            .count = tx->count,
            .stride = tx->stride,
            .length = length,
        };
        bool probe = tx->attempts[fragment] && terminal_probe(w,tx)==fragment;
        uint64_t retry_stamp = w->trace && tx->attempts[fragment] ? net_trace_now_us(w) : 0;
        net_bundle_plan_t bundle = {0};
        will_wcp_status_t status =
            net_emit_tx(w, p, &h, length ? tx->data + offset : NULL, tx, &bundle);
        if (status == WILL_WCP_TIMEOUT) {
            net_finish(w, tx, status);
            return NET_SEND_PROGRESS;
        }
        if (status == WILL_WCP_BUSY) {
            /* Preserve the weighted turn across completions. Otherwise a
             * different lane can refill ESP-NOW before the PHY can switch. */
            w->turn = turn;
            return NET_SEND_BUSY;
        }
        if(status==WILL_WCP_OK && w->peer_fairness){
            if(w->peer_turn[lane] && w->peer_turn[lane]!=tx->dst)++w->stats.qos_peer_switches;
            w->peer_turn[lane]=tx->dst;
            if(boost && qos_boost)++w->stats.qos_short_boosts;
            if(displaced_fresh)++w->stats.qos_fresh_deferred;
        }
        if(status==WILL_WCP_OK && net_single_fast(w))++w->stats.single_fast_admit;
        /* Observe only actual non-BUSY submission outcomes, never mere
         * scheduler scans or driver-credit refusals. */
        if (status == WILL_WCP_OK && !tx->sequence && best_other_pending &&
            net_tx_multifrag(w,tx))
            ++w->stats.multifrag_overlap_starts;
        if (tx->count > 1 && (tx->attempts[fragment] || status != WILL_WCP_OK))
            net_multifrag_pressure(w,tx);
        if (boost) {
            w->guard_cooldown = 2;
            ++w->stats.control_boosts;
        } else if (w->guard_cooldown)
            --w->guard_cooldown;
        if (status == WILL_WCP_OK && net_tx_multifrag(w,tx)) {
            if (p->multifrag_last_ticket && p->multifrag_last_ticket != tx->ticket)
                ++w->stats.multifrag_interleaves;
            p->multifrag_last_ticket = tx->ticket;
        }
        tx->busy_until = 0;
        if (!tx->sequence) {
            tx->multi_active = w->adaptive && w->config.secure && tx->reliable &&
                tx->count > 1 && w->config.multi_rto;
            tx->sequence = ++p->sequence[lane];
            tx->first_sent = w->now;
            uint64_t wait = w->now - tx->enqueued;
            w->stats.queue_wait_ms[lane] += wait;
            if (wait > w->stats.queue_max_wait_ms[lane])
                w->stats.queue_max_wait_ms[lane] = wait;
        }
        uint32_t base_rto = tx->multi_active ? net_multi_rto(p,tx->count)
            : p->rto ? p->rto : w->config.retry_ms;
        /* Independent bulk floor: short RTT is not a bidirectional page
         * burst completion time. Leave explicit gap repair and hard TTL. */
        if (w->adaptive && tx->count>1 && w->bulk_rto_floor>base_rto)
            base_rto=w->bulk_rto_floor;
        if (tx->attempts[fragment] && status==WILL_WCP_OK) { WST(WST_RETRY,tx->type,tx->transaction,(tx->fast & bit(fragment))?1:0); }
        if (tx->attempts[fragment] && status == WILL_WCP_OK) {
            WFT_EVENT(WFT_RETRY,tx->type,tx->dst,fragment,tx->transaction,tx->sequence,(tx->fast & bit(fragment))?1:0);
        }
        if (w->trace && tx->attempts[fragment] && status == WILL_WCP_OK)
            net_trace_retry(w,tx,(unsigned)fragment,retry_stamp);
        if (w->trace && status == WILL_WCP_OK && tx->count > 1) {
            if (tx->attempts[fragment]) {
                ++w->trace->retried_fragments;
                if (tx->attempts[fragment] == 1 && (tx->fast & bit(fragment)))
                    ++w->trace->fast_fragments;
            } else ++w->trace->new_fragments;
        }
        if (w->trace && tx->attempts[fragment]) {
            will_wcp_trace_t *t = w->trace;
            if (status != WILL_WCP_OK) ++t->retry_submit_error;
            else {
                bool fast = tx->attempts[fragment] == 1 && (tx->fast & bit(fragment));
                if (tx->count == 1) ++t->retry_single;
                else {
                    ++t->retry_multi;
                    if (tx->sent == full(tx->count)) ++t->retry_multi_full_sent;
                    if (tx->acknowledged) ++t->retry_multi_progress;
                    else ++t->retry_multi_no_progress;
                }
                if (fast) ++t->retry_fast;
                else if (tx->count == 1) ++t->retry_deadline_single;
                else ++t->retry_deadline_multi;
                uint64_t late = w->now >= tx->deadline[fragment]
                    ? w->now - tx->deadline[fragment] : 0;
                uint32_t ms = late > UINT32_MAX ? UINT32_MAX : (uint32_t)late;
                t->retry_late_ms_total += ms;
                if (ms > t->retry_late_ms_max) t->retry_late_ms_max = ms;
                t->retry_rto_ms_total += base_rto;
                if (base_rto > t->retry_rto_ms_max) t->retry_rto_ms_max = base_rto;
            }
        }
        if (tx->attempts[fragment]) {
            ++w->stats.retries;
            if (tx->count > 1)
                ++w->stats.fragment_retries;
        }
        if (tx->attempts[fragment] == 1 && (tx->fast & bit(fragment)))
            ++w->stats.fast_retries;
        uint64_t delay = base_rto;
        unsigned attempt = tx->attempts[fragment]++;
        if(tx->multi_active){
            if(attempt || status!=WILL_WCP_OK)
                tx->multi_tainted=true; /* Karn, including uncertain submission */
            else {
                tx->multi_anchor=(uint8_t)fragment+1;
                tx->multi_fresh_ms=(uint32_t)w->now;
                /* Sliding windows may admit fresh fragments before the
                 * feedback for the previous latest fragment arrives, even
                 * without ever filling the window. Track one stable fresh
                 * anchor per rolling progress interval; the latest anchor
                 * is still used for terminal ACK. No per-fragment array. */
                unsigned window=p->status.compact?6:WINDOW;
                if(tx->count>window&&!tx->multi_window_anchor){
                    tx->multi_window_anchor=tx->multi_anchor;
                    tx->multi_window_ms=tx->multi_fresh_ms;
                }
            }
            /* Once per message, timer loss/ambiguity conservatively raises
             * the class estimate for future sends. Fast gaps do not train
             * loss backoff; this retry itself retains the pre-backoff base. */
            if(attempt && status==WILL_WCP_OK && !tx->multi_backed_off &&
               !(attempt==1 && (tx->fast&bit(fragment)))){
                tx->multi_backed_off=true;
                unsigned cls=net_multi_class(tx->count);
                unsigned raised=base_rto+base_rto/2;
                p->multi_rto[cls].rto=raised>500?500:(uint16_t)raised;
                if(w->trace)++w->trace->multi_rto_backoffs[cls];
            }
        }
        if(probe && status==WILL_WCP_OK){
            tx->multi_probe_used=true;
            if(w->trace)++w->trace->multi_probe_sent;
            /* Allow a short (<=20 ms), one-shot terminal feedback window;
             * true multiple loss still falls back to ordinary timers. */
            uint64_t wait=w->now+(base_rto<20?base_rto:20);
            uint64_t limit=tx->first_sent+1500;
            if(tx->expires&&tx->expires<limit)limit=tx->expires;
            if(wait>limit)wait=limit;
            for(unsigned f=0;f<tx->count;++f)
                if(f!=(unsigned)fragment&&!(tx->acknowledged&bit(f))&&
                   tx->attempts[f]==1&&!(tx->fast&bit(f))&&tx->deadline[f]<wait){
                    tx->deadline[f]=wait;
                    if(w->trace)++w->trace->multi_probe_deferred;
                }
        }
        delay <<= attempt < 5 ? attempt : 5;
        /* A clean short compact burst receives feedback as a window, not
         * one ACK per fresh fragment. The optional service margin covers
         * receiver coalescing and owner/driver admission, but cannot defer
         * an explicit gap or extend an already accepted user's deadline. */
        bool grace = !tx->multi_active && w->adaptive && w->config.secure && tx->reliable &&
            p->status.compact && tx->count > 1 && tx->count <= 6 && !attempt &&
            status == WILL_WCP_OK && w->config.compact_feedback_grace_ms;
        uint64_t baseline_delay = delay;
        if (grace)
            delay += w->config.compact_feedback_grace_ms;
        if (w->adaptive && delay > 500)
            delay = 500;
        tx->deadline[fragment] = w->now + delay;
        if (w->adaptive && tx->deadline[fragment] > tx->first_sent + 1500)
            tx->deadline[fragment] = tx->first_sent + 1500;
        if (grace && w->trace) {
            uint64_t original = w->now + (baseline_delay > 500 ? 500 : baseline_delay);
            uint64_t offered = tx->deadline[fragment];
            if (tx->expires && offered > tx->expires) offered = tx->expires;
            if (offered > original) {
                ++w->trace->feedback_grace_applied;
                w->trace->feedback_grace_ms_total += (uint32_t)(offered - original);
            }
        }
        /* Compact receivers defer a bitmap for contiguous progress within
         * one window. A single-frame RTT starts too early for the first
         * fragments: give the burst one RTT from its last fresh submission.
         * Never postpone a reported gap, a retry, or the total deadline. */
        if (w->adaptive && p->status.compact && tx->count <= 6 && !attempt) {
            for (int f = 0; f < fragment; ++f)
                if (tx->attempts[f] == 1 && !(tx->fast & bit(f)) &&
                    !(tx->acknowledged & bit(f)) && tx->deadline[f] > w->now &&
                    tx->deadline[f] < tx->deadline[fragment])
                    tx->deadline[f] = tx->deadline[fragment];
        }
        tx->sent |= bit(fragment);
        if (status == WILL_WCP_OK && bundle.count) net_bundle_commit(w, p, &bundle);
        if (!tx->reliable)
            net_finish(w, tx, status);
        return NET_SEND_PROGRESS;
    }
    return NET_SEND_NONE;
}

/* A2 only reserves capacity for genuine queued application synchronization.
 * Previously submitted P0 awaiting ACK does not hold the data reservation.
 * Ordinary page/feedback protocol continues through the unchanged scheduler. */
static bool headroom_pending(will_wcp_t *w){
    if(w->headroom_business_only)return short_ready(w,false,false,true);
    return (w->control_count!=0 && !net_piggy_idle_hold(w)) ||
           short_ready(w,false,false,false);
}
void will_wcp_flush(will_wcp_t *w) {net_flush_budget(w,8);}
void net_flush_budget(will_wcp_t *w,unsigned quota) {
    if (!w || !w->running)return;
    if (!w->control_count && !w->stats.queue_depth[0] &&
        !w->stats.queue_depth[1] && !w->stats.queue_depth[2]){
        if(w->data_headroom)net_data_headroom(w,false);
        return;
    }
    const will_wcp_transport_t *transport = &w->config.transport;
    for (unsigned i = 0; i < quota; ++i) {
        net_refresh_tx(w);
        if(w->data_headroom)
            net_data_headroom(w,headroom_pending(w));
        /* Do not refill data while a refused control turn is draining.
         * A data-only gate never holds back control traffic. */
        if ((w->control_count || w->stats.queue_depth[0]) && net_credit_defer(w, 0))
            break;
        if (transport->can_send && !transport->can_send(transport->ctx)) {
            net_credit_arm(w, UINT8_MAX, 0);
            break;
        }
        if (net_piggy_turn(w)) {
            unsigned old_turn = w->turn;
            net_send_step_t piggy = send_application(w, true);
            if (piggy == NET_SEND_PROGRESS) {
                w->control_burst = 0;
                continue;
            }
            /* A refused carrier may arm the data credit gate; it never
             * prevents the ordinary control turn from attempting feedback. */
            w->turn = old_turn;
            if (piggy == NET_SEND_NONE && net_piggy_idle_hold(w)) break;
        }
        bool overdue = w->control_count && w->control[w->control_cursor].hold_until &&
            net_piggy_now(w) >= w->control[w->control_cursor].hold_until;
        bool application_first = !overdue && w->control_burst >= 4;
        net_send_step_t step = application_first ? send_application(w, false)
            : net_credit_defer(w, 0) ? NET_SEND_NONE : net_send_control(w);
        if (step == NET_SEND_NONE ||
            (application_first && step == NET_SEND_BUSY && net_credit_gate(w, 1))) {
            application_first = !application_first;
            step = application_first ? send_application(w, false)
                : net_credit_defer(w, 0) ? NET_SEND_NONE : net_send_control(w);
        }
        if (step != NET_SEND_PROGRESS)
            break;
        if (application_first)
            w->control_burst = 0;
        else if (w->control_burst < 4)
            ++w->control_burst;
    }
    if(w->data_headroom)
        net_data_headroom(w,headroom_pending(w));
}
