#include "net_internal.h"

void net_finish(will_wcp_t *w, tx_t *tx, will_wcp_status_t result) {
    ++w->progress;
    will_wcp_complete_t done = tx->done;
    void *ctx = tx->ctx;
    /* Release partial assemblies promptly. If CANCEL is lost the receiver's
     * expiry timer still bounds the lifetime of the assembly. */
    if (tx->sequence && tx->reliable &&
        (result == WILL_WCP_CANCELLED ||
         (result == WILL_WCP_TIMEOUT && tx->count > 1)) &&
        w->running) {
        uint8_t lane = tx->priority;
        peer_t *peer = &w->peers[tx->dst];
        if (tx->count > 1) {
            peer->cancelled_sequence = tx->sequence;
            peer->cancelled_lane = lane;
        }
        net_control(w, tx->dst, WILL_WCP_CANCEL, peer->status.epoch,
                    tx->sequence, &lane, 1);
    }
    if (tx->count > 1 && result == WILL_WCP_OK)
        w->peers[tx->dst].cancelled_sequence = 0;
    --w->stats.queue_depth[tx->priority];
    if (tx->length > 256)
        --w->large;
    if (tx->data != tx->local)
        for (unsigned slot = 0; slot < 4; ++slot)
            if (tx->data == w->payload[slot])
                w->occupied[slot] = false;
    *tx = (tx_t){0};
    if (result == WILL_WCP_TIMEOUT)
        ++w->stats.timeouts;
    if (result == WILL_WCP_REJECTED)
        ++w->stats.rejected;
    if (done)
        done(result, ctx);
}

int net_replay_result(replay_t *r, uint32_t sequence) {
    if (sequence > r->high)
        return 0;
    unsigned age = r->high - sequence;
    if (age >= 64)
        return -1;
    if (!(r->seen & bit(age)))
        return 0;
    return (r->accepted & bit(age)) ? 1 : -1;
}

void net_record(replay_t *r, uint32_t sequence, bool accepted) {
    if (sequence > r->high) {
        unsigned shift = sequence - r->high;
        r->seen = shift < 64 ? r->seen << shift : 0;
        r->accepted = shift < 64 ? r->accepted << shift : 0;
        r->high = sequence;
    }
    unsigned age = r->high - sequence;
    if (age < 64) {
        r->seen |= bit(age);
        if (accepted)
            r->accepted |= bit(age);
    }
}

/* Jacobson/Karels estimator, scaled to keep fractional milliseconds. */
static void sample_rtt(peer_t *p, uint32_t ms) {
    if (!ms)
        ms = 1;
    if (!p->srtt8) {
        p->srtt8 = ms * 8;
        p->variance4 = ms * 2;
    } else {
        uint32_t mean = p->srtt8 / 8;
        uint32_t error = mean > ms ? mean - ms : ms - mean;
        p->variance4 = (3 * p->variance4 + 2) / 4 + error;
        p->srtt8 = p->srtt8 - mean + ms;
    }
    uint32_t rto = p->srtt8 / 8 + p->variance4;
    p->rto = rto < 20 ? 20 : rto > 500 ? 500 : rto;
    p->status.rto_ms = p->rto;
}

static void handle_one(will_wcp_t *w, const will_wcp_header_t *h,
                       const uint8_t *data) {
    if (h->length != (h->type == WILL_WCP_WINDOW ? 9 : 1) ||
        data[0] > WILL_WCP_P2)
        return;
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        tx_t *tx = &w->tx[i];
        if (tx->dst != h->src || !tx->reliable || !tx->sent ||
            tx->sequence != h->transaction || tx->priority != data[0])
            continue;
        if (h->type == WILL_WCP_WINDOW) {
            uint64_t received = will_wcp_read_le(data + 1, 8);
            if (!received && w->peers[h->src].status.compact && tx->count > 1) {
                /* Receiver has no assembly slot. Wait without consuming
                 * another attempt or extending the message deadline. */
                ++w->stats.busy_windows;
                if (!tx->acknowledged && !tx->busy_until)
                    tx->busy_until = w->now + 30;
                return;
            }
            received &= tx->sent;
            uint64_t fresh = received & ~tx->acknowledged;
            if (!fresh || (received | tx->acknowledged) == full(tx->count))
                return;
            tx->acknowledged |= received;
            w->peers[h->src].status.seen_ms = w->now;
            /* One early retry per gap. Repeated bitmaps cannot drain retries. */
            for (unsigned f = 0; f + 1 < tx->count; ++f)
                if ((fresh >> (f + 1)) && !(tx->acknowledged & bit(f)) &&
                    tx->attempts[f] == 1 && !(tx->fast & bit(f))) {
                    tx->fast |= bit(f);
                    tx->deadline[f] = w->now;
                }
            /* A WINDOW always lacks at least one fragment. A retry of that
               fragment elicits the terminal ACK when the original ACK was lost.
             */
        } else if (h->type == WILL_WCP_NACK) {
            w->peers[h->src].status.seen_ms = w->now;
            net_finish(w, tx, WILL_WCP_REJECTED);
        } else if (tx->sent == full(tx->count)) {
            uint64_t elapsed = w->now - tx->first_sent;
            peer_t *p = &w->peers[h->src];
            p->status.seen_ms = w->now;
            p->last_activity_tx = tx->first_sent;
            if (w->adaptive && tx->count == 1 && tx->attempts[0] == 1 &&
                elapsed <= 5000)
                sample_rtt(p, (uint32_t)elapsed);
            size_t index =
                w->stats.rtt_count % (sizeof(w->rtt) / sizeof(w->rtt[0]));
            w->rtt[index] =
                elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
            ++w->stats.rtt_count;
            w->stats.rtt_total_ms += elapsed;
            if (elapsed > w->stats.rtt_max_ms)
                w->stats.rtt_max_ms = elapsed;
            net_finish(w, tx, WILL_WCP_OK);
        }
        break;
    }
}

void net_handle_reply(will_wcp_t *w, const will_wcp_header_t *h,
                      const uint8_t *data) {
    if (h->type == WILL_WCP_WINDOW || h->length == 1) {
        handle_one(w, h, data);
        return;
    }
    /* Batch format exists only within a secure compact session. Validate
     * the whole format before running callbacks or changing any send slot. */
    if (!w->config.secure || !w->peers[h->src].status.compact ||
        h->length < 10 || h->length > 25 || h->length % 5 ||
        h->transaction != will_wcp_read_le(data + 1, 4)) {
        ++w->stats.invalid;
        return;
    }
    for (unsigned i = 0; i < h->length; i += 5) {
        if (data[i] > WILL_WCP_P2 || !will_wcp_read_le(data + i + 1, 4)) {
            ++w->stats.invalid;
            return;
        }
        for (unsigned j = 0; j < i; j += 5)
            if (!memcmp(data + j, data + i, 5)) {
                ++w->stats.invalid;
                return;
            }
    }
    will_wcp_header_t item = *h;
    item.length = 1;
    for (unsigned i = 0; i < h->length; i += 5) {
        item.transaction = will_wcp_read_le(data + i + 1, 4);
        handle_one(w, &item, data + i);
    }
}
