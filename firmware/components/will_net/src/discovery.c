#include "net_internal.h"

void net_lose_peer(will_wcp_t *w, peer_t *p) {
    ++w->progress;
    unsigned id = p->config.id;
    p->status.online = p->status.clock_valid = p->status.piggyback = false;
    p->status.control_mux = false;
    p->status.control_bundle = false;
    p->challenge = 0;
    p->p2p_ack = p->p2p_taken_ack = p->multi_fragment = false;
    p->cancelled_sequence = p->cancelled_second_sequence = p->multifrag_last_ticket = 0;
    p->multifrag_backoff = 0;
    p->time_sent = 0;
    p->srtt8 = p->variance4 = p->rto = p->status.rto_ms = 0;
    memset(p->multi_rto, 0, sizeof(p->multi_rto));
    p->last_activity_tx = 0;
    for (unsigned i = 0; i < RX_SLOTS; ++i)
        if (w->rx[i].header.src == id) {
            assembly_t *a = &w->rx[i];
            /* Reusing the same peer epoch must never revive this assembly. */
            net_record(&p->replay[a->header.flags & 3], a->header.sequence,
                       false);
            net_release(w, a);
        }
    for (unsigned i = 0; i < TX_SLOTS; ++i)
        if (w->tx[i].dst == id)
            net_finish(w, &w->tx[i], WILL_WCP_OFFLINE);
}

void net_sync_clock(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                    const uint8_t *data) {
    if (h->length == 9 && data[0] == 0 &&
        w->config.local_id == w->config.time_reference) {
        uint8_t reply[25] = {1};
        memcpy(reply + 1, data + 1, 8);
        will_wcp_write_le(reply + 9, w->now, 8);
        will_wcp_write_le(reply + 17, w->now, 8);
        net_control(w, h->src, WILL_WCP_TIME, h->epoch, 0, reply,
                    sizeof(reply));
    } else if (h->length == 25 && data[0] == 1 &&
               h->src == w->config.time_reference) {
        uint64_t t1 = will_wcp_read_le(data + 1, 8),
                 t2 = will_wcp_read_le(data + 9, 8);
        uint64_t t3 = will_wcp_read_le(data + 17, 8);
        if (!p->time_sent || t1 != p->time_sent || t1 > w->now ||
            w->now - t1 > w->config.heartbeat_ms || t3 < t2 ||
            t3 - t2 > w->now - t1 || t2 > INT64_MAX / 4 || t3 > INT64_MAX / 4 ||
            w->now > INT64_MAX / 4)
            return;
        int64_t offset =
            (((int64_t)t2 - (int64_t)t1) + ((int64_t)t3 - (int64_t)w->now)) / 2;
        if (p->status.clock_valid && w->now > p->clock_sample) {
            int64_t change = offset - p->status.offset_ms;
            /* Reject offset steps when estimating oscillator drift. */
            if (change > -1000 && change < 1000)
                p->status.drift_ppm =
                    (int32_t)(change * 1000000 /
                              (int64_t)(w->now - p->clock_sample));
            else
                p->status.drift_ppm = 0;
        }
        p->status.offset_ms = offset;
        p->status.clock_valid = true;
        p->clock_sample = w->now;
        p->time_sent = 0;
    }
}

void net_probe(will_wcp_t *w, uint64_t now, uint64_t interval) {
    for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        peer_t *p = &w->peers[id];
        if (!p->config.id)
            continue;
        if (!w->page_mode && p->status.online && now - p->status.seen_ms >= interval * 3)
            net_lose_peer(w, p);
        if (p->status.clock_valid && now - p->clock_sample >= interval * 3)
            p->status.clock_valid = false;
        bool page_online = w->page_mode && p->status.online;
        bool sample_clock = w->config.timeslots || w->config.clock_consumer ||
            (!w->page_mode && w->config.time_sync_policy == WILL_TIME_SYNC_LEGACY);
        if (page_online && (!sample_clock || id != w->config.time_reference)) continue;
        if (now < p->next_probe)
            continue;
        /* Suppress only after outbound traffic. Inbound traffic alone
         * cannot show the remote peer that we are alive. */
        /* Marker replaces only the offer limit; older receivers ignore
         * it and return their ordinary two-byte actual limit. */
        uint32_t offer = w->frame_limit > 250 ? 0x57430000u |
            (w->config.secure && w->config.control_bundle ? BUNDLE_OFFER : w->frame_limit) : 0;
        if (offer && w->config.secure && w->config.piggyback) offer |= PIGGY_CAP;
        if (offer && w->config.secure && w->config.control_mux) offer |= CONTROL_MUX_CAP;
        if (offer && w->config.secure) {
            offer |= P2P_ACK_CAP;
            if (w->config.p2p_taken_ack) offer |= P2P_TAKEN_CAP;
            if (w->config.multi_fragment) offer |= MULTIFRAG_CAP;
        }
        if (page_online) {
            p->next_probe = now + interval;
        } else if (p->status.online && p->last_activity_tx &&
            now - p->status.seen_ms < interval &&
            now - p->last_activity_tx < interval) {
            p->next_probe = p->last_activity_tx + interval;
        } else if (net_control(w, id,
                        p->status.online ? WILL_WCP_HEARTBEAT : WILL_WCP_JOIN,
                        p->status.online ? p->status.epoch : 0, p->status.online ? 0 : offer, NULL, 0)) {
            p->next_probe = now + interval;
            if (!p->status.online)
                p->challenge = w->control_sequence;
        }
        /* TIME is optional maintenance, not evidence of membership.
         * A reference still answers authenticated legacy peers; timeslots
         * always require a sample regardless of the local policy. */
        if (sample_clock && p->status.online && id == w->config.time_reference) {
            uint8_t data[9] = {0};
            net_control(w, id, WILL_WCP_TIME, p->status.epoch, 0, data,
                        sizeof(data));
        }
    }
}
