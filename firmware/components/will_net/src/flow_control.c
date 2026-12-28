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

static int eligible(will_wcp_t *w, tx_t *tx) {
    if (tx->busy_until > w->now)
        return -1;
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

static net_send_step_t send_application(will_wcp_t *w) {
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
        if (!w->stats.queue_depth[lane])
            continue;
        tx_t *best = NULL;
        int fragment = -1;
        for (unsigned i = 0; i < TX_SLOTS; ++i) {
            tx_t *tx = &w->tx[i];
            if (!tx->dst || tx->reserved || tx->priority != lane ||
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
        will_wcp_status_t status =
            net_emit(w, p, &h, length ? tx->data + offset : NULL);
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
            tx->sequence = ++p->sequence[lane];
            tx->first_sent = w->now;
            uint64_t wait = w->now - tx->enqueued;
            w->stats.queue_wait_ms[lane] += wait;
            if (wait > w->stats.queue_max_wait_ms[lane])
                w->stats.queue_max_wait_ms[lane] = wait;
        }
        if (tx->attempts[fragment]) {
            ++w->stats.retries;
            if (tx->count > 1)
                ++w->stats.fragment_retries;
        }
        if (tx->attempts[fragment] == 1 && (tx->fast & bit(fragment)))
            ++w->stats.fast_retries;
        uint64_t delay = p->rto ? p->rto : w->config.retry_ms;
        unsigned attempt = tx->attempts[fragment]++;
        delay <<= attempt < 5 ? attempt : 5;
        if (w->adaptive && delay > 500)
            delay = 500;
        tx->deadline[fragment] = w->now + delay;
        if (w->adaptive && tx->deadline[fragment] > tx->first_sent + 1500)
            tx->deadline[fragment] = tx->first_sent + 1500;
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

void will_wcp_flush(will_wcp_t *w) {
    if (!w || !w->running || (!w->control_count && !w->stats.queue_depth[0] &&
                             !w->stats.queue_depth[1] && !w->stats.queue_depth[2]))
        return;
    const will_wcp_transport_t *transport = &w->config.transport;
    for (unsigned i = 0; i < 8; ++i) {
        if (transport->can_send && !transport->can_send(transport->ctx))
            break;
        bool application_first = w->control_burst >= 4;
        net_send_step_t step = application_first ? send_application(w)
                                                 : net_send_control(w);
        if (step == NET_SEND_NONE) {
            application_first = !application_first;
            step = application_first ? send_application(w) : net_send_control(w);
        }
        if (step != NET_SEND_PROGRESS)
            break;
        if (application_first)
            w->control_burst = 0;
        else if (w->control_burst < 4)
            ++w->control_burst;
    }
}
