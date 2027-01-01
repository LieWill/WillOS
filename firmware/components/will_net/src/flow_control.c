#include "willos/short_trace.h"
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

static int eligible(will_wcp_t *w, tx_t *tx) {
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
    unsigned pending = 0;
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

static net_send_step_t send_application(will_wcp_t *w, bool piggy_only) {
    static const uint8_t weights[] = {0, 1, 0, 2, 0, 1, 0};
    bool open = slot_open(w);
    bool urgent = false;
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
        for (unsigned i = 0; i < TX_SLOTS; ++i) {
            tx_t *tx = &w->tx[i];
            if (!tx->dst || tx->reserved || tx->priority != lane ||
                (piggy_only && !net_piggy_candidate(w, tx)) ||
                (boost && (tx->sequence || w->now < tx->enqueued ||
                 w->now - tx->enqueued < w->config.control_guard_ms)) ||
                (best && tx->ticket > best->ticket))
                continue;
            if (lane && !open) {
                ++w->stats.slot_deferred;
                break;
            }
            bool blocked = false;
            for (unsigned j = 0; j < TX_SLOTS; ++j) {
                const tx_t *other = &w->tx[j];
                if (other->reserved || other->dst != tx->dst)
                    continue;
                /* Tickets serialize large messages. The replay window uses
                 * send order instead, since single frames can overtake them. */
                if ((tx->count > 1 && other->count > 1 &&
                     other->ticket < tx->ticket) ||
                    (!tx->sequence && other->reliable &&
                     other->priority == lane && other->sequence &&
                     w->peers[tx->dst].sequence[lane] - other->sequence >=
                         63)) {
                    blocked = true;
                    break;
                }
            }
            int ready = blocked ? -1 : eligible(w, tx);
            if (ready >= 0) {
                best = tx;
                fragment = ready;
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
            p->cancelled_lane != lane &&
            net_control(w, tx->dst, WILL_WCP_CANCEL, p->status.epoch,
                        p->cancelled_sequence, &p->cancelled_lane, 1)) {
            p->cancelled_sequence = 0;
            net_send_step_t step = net_send_control(w);
            if (step == NET_SEND_BUSY)
                w->turn = turn;
            return step;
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
        will_wcp_status_t status =
            net_emit_tx(w, p, &h, length ? tx->data + offset : NULL, tx);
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
        if (boost) {
            w->guard_cooldown = 2;
            ++w->stats.control_boosts;
        } else if (w->guard_cooldown)
            --w->guard_cooldown;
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
        const uint32_t base_rto = tx->multi_active ? net_multi_rto(p,tx->count)
            : p->rto ? p->rto : w->config.retry_ms;
        if (tx->attempts[fragment] && status==WILL_WCP_OK) { WST(WST_RETRY,tx->type,tx->transaction,(tx->fast & bit(fragment))?1:0); }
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
        if (!tx->reliable)
            net_finish(w, tx, status);
        return NET_SEND_PROGRESS;
    }
    return NET_SEND_NONE;
}

void will_wcp_flush(will_wcp_t *w) {net_flush_budget(w,8);}
void net_flush_budget(will_wcp_t *w,unsigned quota) {
    if (!w || !w->running || (!w->control_count && !w->stats.queue_depth[0] &&
                             !w->stats.queue_depth[1] && !w->stats.queue_depth[2]))
        return;
    const will_wcp_transport_t *transport = &w->config.transport;
    for (unsigned i = 0; i < quota; ++i) {
        net_refresh_tx(w);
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
}
