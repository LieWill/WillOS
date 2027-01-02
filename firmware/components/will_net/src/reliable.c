#include "net_internal.h"
#include "willos/flow_trace.h"

/* Adaptive admission affects the next ticket, not its already admitted
 * siblings. Two later clean full-message completions restore overlap.
 * The only triggers are an actual fragment retry/uncertain submit or
 * an authenticated matched empty WINDOW (receiver assembly pressure). */
void net_multifrag_pressure(will_wcp_t *w, tx_t *tx) {
    if (!net_tx_multifrag(w,tx) ||
        (w->multifrag_policy != WILL_WCP_MULTIFRAG_ADAPTIVE &&
         w->multifrag_policy != WILL_WCP_MULTIFRAG_BIDI)) return;
    tx->multifrag_pressured = true;
    w->peers[tx->dst].multifrag_backoff = 2;
    ++w->stats.multifrag_pressure_events;
}

void net_finish(will_wcp_t *w, tx_t *tx, will_wcp_status_t result) {
    WFT_EVENT(WFT_TX_FINISH,tx->type,tx->dst,tx->priority,tx->transaction,tx->sequence,result);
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
            if (peer->multi_fragment && peer->cancelled_sequence) {
                peer->cancelled_second_sequence = tx->sequence;
                peer->cancelled_second_lane = lane;
            } else {
                peer->cancelled_sequence = tx->sequence;
                peer->cancelled_lane = lane;
            }
        }
        net_control(w, tx->dst, WILL_WCP_CANCEL, peer->status.epoch,
                    tx->sequence, &lane, 1);
    }
    peer_t *peer = &w->peers[tx->dst];
    if (tx->sequence && net_tx_multifrag(w,tx) &&
        (w->multifrag_policy == WILL_WCP_MULTIFRAG_ADAPTIVE ||
         w->multifrag_policy == WILL_WCP_MULTIFRAG_BIDI)) {
        if (result == WILL_WCP_TIMEOUT)
            net_multifrag_pressure(w,tx);
        else if (result == WILL_WCP_OK && !tx->multifrag_pressured &&
                 peer->multifrag_backoff)
            --peer->multifrag_backoff;
    }
    if (tx->count > 1 && peer->multifrag_last_ticket == tx->ticket)
        peer->multifrag_last_ticket = 0;
    if (tx->count > 1 && result == WILL_WCP_OK && !peer->multi_fragment)
        peer->cancelled_sequence = 0;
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

/* Observe the last successfully submitted fresh fragment. A WINDOW
 * explicitly acknowledging that fragment can train an estimate only when
 * it leaves no earlier reported hole. A terminal ACK trains at most once
 * for that same anchor; any retry/uncertain submission taints the whole
 * message under Karn. This intentionally learns owner/feedback service
 * latency and does not claim a physical-radio RTT. */
static void multi_feedback(will_wcp_t *w, peer_t *p, tx_t *tx, uint64_t fresh,
                           bool terminal) {
    if(!tx->multi_active)return;
    if(tx->multi_probe_used&&!tx->multi_probe_reported){
        tx->multi_probe_reported=true;
        if(w->trace)++w->trace->multi_probe_feedback;
    }
    unsigned anchor=tx->multi_anchor;
    uint32_t anchor_ms=tx->multi_fresh_ms;
    if(!terminal){
        unsigned stable=tx->multi_window_anchor;
        bool stable_reported=stable&&(fresh&bit(stable-1));
        if((!anchor||!(fresh&bit(anchor-1)))&&stable_reported){
            anchor=stable;
            anchor_ms=tx->multi_window_ms;
        }
        if(stable_reported)tx->multi_window_anchor=0;
    }
    if(!anchor||tx->multi_sampled_anchor>=anchor||
       (!terminal&&!(fresh&bit(anchor-1))))
        return;
    tx->multi_sampled_anchor=(uint8_t)anchor;
    unsigned cls=net_multi_class(tx->count);
    will_wcp_trace_t *t=w->trace;
    if(tx->multi_tainted){
        if(t)++t->multi_karn_skips[cls];
        return;
    }
    if((terminal&&anchor!=tx->count)||
       (!terminal&&((tx->acknowledged&full(anchor))!=full(anchor)||
                    (tx->acknowledged&(tx->acknowledged+1))))){
        if(t)++t->multi_ambiguous_skips[cls];
        return;
    }
    /* The 32-bit difference wraps naturally; the hard ticket lifetime
     * limits any valid sample to <=1500 ms. Samples >500 are not used. */
    uint32_t ms=(uint32_t)w->now-anchor_ms;
    if(ms>500){
        if(t)++t->multi_out_of_range[cls];
        return;
    }
    if(!ms)ms=1;
    multi_rto_t *m=&p->multi_rto[cls];
    if(!m->srtt8){
        m->srtt8=(uint16_t)(ms*8);
        m->variance4=(uint16_t)(ms*2);
    }else{
        uint32_t mean=m->srtt8/8;
        uint32_t error=mean>ms?mean-ms:ms-mean;
        m->variance4=(uint16_t)((3u*m->variance4+2)/4+error);
        m->srtt8=(uint16_t)(m->srtt8-mean+ms);
    }
    unsigned rto=m->srtt8/8+m->variance4;
    m->rto=rto<20?20:rto>500?500:(uint16_t)rto;
    if(t){
        ++t->multi_rtt_samples[cls];
        if(terminal)++t->multi_terminal_samples[cls];else ++t->multi_window_samples[cls];
        t->multi_rtt_ms_total[cls]+=ms;
        if(ms>t->multi_rtt_ms_max[cls])t->multi_rtt_ms_max[cls]=ms;
        t->multi_rto_ms_total[cls]+=m->rto;
        if(m->rto>t->multi_rto_ms_max[cls])t->multi_rto_ms_max[cls]=m->rto;
    }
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
        WFT_EVENT(WFT_ACK_MATCH,h->type,h->src,data[0],tx->transaction,tx->sequence,
                  h->type==WILL_WCP_WINDOW?(uint32_t)will_wcp_read_le(data+1,8):0);
        if (h->type == WILL_WCP_WINDOW) {
            uint64_t received = will_wcp_read_le(data + 1, 8);
            if (!received && w->peers[h->src].status.compact && tx->count > 1) {
                /* Receiver has no assembly slot. Wait without consuming
                 * another attempt or extending the message deadline. */
                ++w->stats.busy_windows;
                if (!tx->acknowledged && !tx->busy_until) {
                    net_multifrag_pressure(w,tx);
                    tx->busy_until = w->now + 30;
                }
                return;
            }
            received &= tx->sent;
            uint64_t fresh = received & ~tx->acknowledged;
            if (!fresh || (received | tx->acknowledged) == full(tx->count))
                return;
            net_trace_feedback(w,tx,h->type,fresh);
            tx->acknowledged |= received;
            multi_feedback(w,&w->peers[h->src],tx,fresh,false);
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
            net_trace_feedback(w,tx,h->type,full(tx->count));
            multi_feedback(w,p,tx,full(tx->count),true);
            p->status.seen_ms = w->now;
            p->last_activity_tx = tx->first_sent;
            if (w->adaptive && tx->count == 1 && tx->attempts[0] == 1 &&
                elapsed <= 5000) {
                sample_rtt(p, (uint32_t)elapsed);
                if (w->trace) {
                    will_wcp_trace_t *t = w->trace;
                    uint32_t ms = elapsed ? (uint32_t)elapsed : 1;
                    unsigned bin = ms <= 10 ? 0 : ms <= 20 ? 1 :
                        ms <= 40 ? 2 : ms <= 80 ? 3 : ms <= 160 ? 4 : 5;
                    ++t->rtt_samples;
                    ++t->rtt_sample_hist[bin];
                    t->rtt_sample_ms_total += ms;
                    if (ms > t->rtt_sample_ms_max) t->rtt_sample_ms_max = ms;
                    t->rto_sample_ms_total += p->rto;
                    if (p->rto > t->rto_sample_ms_max) t->rto_sample_ms_max = p->rto;
                }
            }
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
