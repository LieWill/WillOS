#include "net_internal.h"

enum { FEEDBACK_NONE, FEEDBACK_QUIET, FEEDBACK_GAP, FEEDBACK_PROGRESS };

void net_release(will_wcp_t *w, assembly_t *a) {
    a->report_due = a->feedback_quiet_limit = 0;
    a->feedback_seen = a->feedback_reason = 0;
    a->header.src = 0;
    --w->stats.reassembly_used;
}

static void respond(will_wcp_t *w, const will_wcp_header_t *h, uint8_t type,
                 uint64_t received, bool fresh_code_ack) {
    uint8_t data[9] = {h->flags & 3};
    will_wcp_write_le(data + 1, received, 8);
    if (w->trace) {
        if (type == WILL_WCP_ACK) ++w->trace->feedback_generated_ack;
        else if (type == WILL_WCP_NACK) ++w->trace->feedback_generated_nack;
        else if (type == WILL_WCP_WINDOW) {
            ++w->trace->feedback_generated_window;
            /* The advance timer passes the actual assembly header. Count
             * generated feedback by deadline cause, separately from TX. */
            if (w->feedback_priority && received)
                for (unsigned i = 0; i < RX_SLOTS; ++i)
                    if (h == &w->rx[i].header) {
                        switch (w->rx[i].feedback_reason) {
                        case FEEDBACK_GAP: ++w->trace->feedback_gap_reports; break;
                        case FEEDBACK_QUIET: ++w->trace->feedback_quiet_reports; break;
                        case FEEDBACK_PROGRESS: ++w->trace->feedback_progress_reports; break;
                        default: break;
                        }
                        break;
                    }
        }
    }
    uint64_t hold = 0;
    if (fresh_code_ack && w->config.piggyback && w->config.secure &&
        w->peers[h->src].status.piggyback) {
        uint64_t t = net_piggy_now(w);
        hold = t <= UINT64_MAX - PIGGY_HOLD_MS ? t + PIGGY_HOLD_MS : 0;
    }
    if (!net_control_hold(w, h->src, type, h->epoch, h->sequence, data,
                     type == WILL_WCP_WINDOW ? 9 : 1, hold) && w->trace)
        ++w->trace->feedback_enqueue_failed;
}
void net_respond(will_wcp_t *w, const will_wcp_header_t *h, uint8_t type,
                 uint64_t received) {
    respond(w, h, type, received, false);
}

static void deliver(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                    const uint8_t *data, size_t length) {
    will_wcp_message_t msg = {.peer = h->src,
                              .type = h->type,
                              .transaction = h->transaction,
                              .data = data,
                              .length = length};
    w->implicit_ack = w->taken_submitted = false;
    if (w->trace) ++w->trace->rx_complete_messages;
    bool accepted = w->handlers[h->type].fn &&
                    w->handlers[h->type].fn(w, &msg, w->handlers[h->type].ctx);
    if (h->flags & WILL_WCP_RELIABLE) {
        net_record(&p->replay[h->flags & 3], h->sequence, accepted);
        if (accepted && w->implicit_ack && h->count == 1) {
            if (h->type==WILL_WCP_P2P_ACQUIRE && will_wcp_peer_p2p_ack(w,h->src))
                ++w->stats.p2p_implicit_ack_tx;
            return;
        }
        if (accepted && h->type==WILL_WCP_P2P_TRANSFER && h->count>1 &&
            w->taken_submitted && will_wcp_taken_ack_enabled(w,h->src)) {
            ++w->stats.p2p_taken_ack_tx;
            return;
        }
        respond(w, h, accepted ? WILL_WCP_ACK : WILL_WCP_NACK, 0,
                accepted && h->type == WILL_WCP_CODE_DATA);
    }
}

/* A verified first fragment of an immediate typed reply proves only that
 * the request reached the peer. Leave the RPC/fetch deadline and business
 * result handling with the application until the reply is complete. */
static will_wcp_type_t request_for(will_wcp_type_t reply) {
    switch (reply) {
    case WILL_WCP_PAGE_DATA: return WILL_WCP_PAGE_REQ;
    case WILL_WCP_PAGE_RESULT: return WILL_WCP_PAGE_COMMIT;
    case WILL_WCP_CODE_DATA: return WILL_WCP_CODE_REQ;
    case WILL_WCP_TASK_RESULT: return WILL_WCP_TASK_CREATE;
    case WILL_WCP_APPLY_RESULT: return WILL_WCP_APPLY;
    case WILL_WCP_MEM_FETCH_RESULT: return WILL_WCP_MEM_FETCH;
    case WILL_WCP_P2P_TRANSFER: case WILL_WCP_P2P_REDIRECT: return WILL_WCP_P2P_ACQUIRE;
    default: return 0;
    }
}

static void confirm_reply_fragment(will_wcp_t *w, peer_t *p,
                                   const will_wcp_header_t *h, const uint8_t *data) {
    if (!w->config.secure || !p->status.compact || !h->transaction ||
        h->fragment || !(h->flags & WILL_WCP_RELIABLE))
        return;
    will_wcp_type_t type = request_for(h->type);
    if (!type || !w->handlers[h->type].fn)
        return;
    bool p2p = type == WILL_WCP_P2P_ACQUIRE;
    if (p2p && (!will_wcp_peer_p2p_ack(w,h->src) || h->length < WILL_WCP_P2P_KEY_BYTES ||
        (h->type == WILL_WCP_P2P_REDIRECT && (h->count != 1 || h->length != WILL_WCP_P2P_REDIRECT_BYTES)) ||
        (h->type == WILL_WCP_P2P_TRANSFER && (h->count < 2 || !h->stride ||
            h->length != h->stride || h->count != (WILL_WCP_P2P_TRANSFER_BYTES+h->stride-1u)/h->stride)))) return;
    tx_t *match = NULL;
    for (unsigned i = 0; i < TX_SLOTS; ++i) {
        tx_t *tx = &w->tx[i];
        if (tx->dst != h->src || tx->type != type ||
            tx->transaction != h->transaction || !tx->reliable ||
            tx->reserved || tx->count != 1 || tx->sent != 1 || !tx->sequence)
            continue;
        if (p2p && (tx->length != WILL_WCP_P2P_KEY_BYTES ||
                    memcmp(tx->data,data,WILL_WCP_P2P_KEY_BYTES))) continue;
        if (match)
            return; /* ambiguous application transaction ID */
        match = tx;
    }
    if (match) {
        ++w->stats.fragment_acks;
        if (p2p) ++w->stats.p2p_implicit_ack_rx;
        net_finish(w, match, WILL_WCP_OK);
    }
}

static void schedule_feedback(will_wcp_t *w, assembly_t *a, bool fresh) {
    bool contiguous = (a->received & (a->received + 1)) == 0;
    const bool short_window = a->header.count <= 6;
    if (!a->report_due) {
        a->feedback_seen = 0;
        a->feedback_reason = FEEDBACK_NONE;
        a->feedback_quiet_limit = w->now + 8;
    }
    if (fresh && a->feedback_seen < 6) ++a->feedback_seen;
    /* Hole or duplicate: prompt feedback, including late tail. Do not let
     * later contiguous progress move an already urgent deadline. */
    if (!fresh || !contiguous) {
        uint64_t due = w->now + 1;
        if (!a->report_due || due < a->report_due) {
            a->report_due = due;
            a->feedback_reason = FEEDBACK_GAP;
        } else if (a->feedback_reason == FEEDBACK_QUIET)
            a->feedback_reason = FEEDBACK_GAP;
        return;
    }
    if (a->report_due && (a->feedback_reason == FEEDBACK_GAP ||
                        a->feedback_reason == FEEDBACK_PROGRESS ||
                        a->report_due <= w->now))
        return;
    /* A compact short burst can finish without progress feedback. Larger
     * messages need credits: at six new fragments report immediately-ish,
     * otherwise coalesce contiguous arrivals for at most 8 ms from the
     * initial progress and 4 ms since the latest. */
    if (!short_window && a->feedback_seen >= 6) {
        uint64_t due = w->now + 1;
        if (!a->report_due || due < a->report_due) a->report_due = due;
        a->feedback_reason = FEEDBACK_PROGRESS;
    } else {
        uint64_t due = w->now + (short_window ? 8 : 4);
        if (!short_window && due > a->feedback_quiet_limit)
            due = a->feedback_quiet_limit;
        a->report_due = due;
        a->feedback_reason = FEEDBACK_QUIET;
    }
}

void net_application(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                     const uint8_t *data, bool compact) {
    if (!w->config.secure && h->type >= WILL_WCP_PAGE_REQ &&
        (h->type <= WILL_WCP_TASK_RESULT || h->type >= WILL_WCP_VIEW)) {
        ++w->stats.auth_failed;
        return;
    }
    if (h->flags & WILL_WCP_RELIABLE) {
        int result = net_replay_result(&p->replay[h->flags & 3], h->sequence);
        if (result) {
            ++w->stats.duplicates;
            if (w->trace) ++w->trace->rx_replay_duplicate;
            net_respond(w, h, result > 0 ? WILL_WCP_ACK : WILL_WCP_NACK, 0);
            return;
        }
    }
    if (h->count == 1) {
        if (compact && p->multi_fragment)
            for (unsigned i = 0; i < RX_SLOTS; ++i) {
                assembly_t *r = w->rx + i;
                if (r->header.src == h->src && r->header.epoch == h->epoch &&
                    r->header.sequence == h->sequence &&
                    (r->header.flags & 3) == (h->flags & 3)) {
                    net_record(&p->replay[h->flags & 3], h->sequence, false);
                    net_release(w,r);
                    net_respond(w,h,WILL_WCP_NACK,0);
                    return;
                }
            }
        if (h->flags & WILL_WCP_RELIABLE)
            p->status.seen_ms = w->now;
        if (compact && h->type == WILL_WCP_P2P_REDIRECT)
            confirm_reply_fragment(w,p,h,data);
        deliver(w, p, h, data, h->length);
        return;
    }
    assembly_t *a = NULL;
    unsigned same_peer = 0;
    if (compact && p->multi_fragment) {
        /* The authenticated session and priority lane are part of identity;
         * no partial assembly is superseded by another in-flight sequence.
         * Re-use the existing bounded slot pool, not one pool per peer. */
        assembly_t *free_slot = NULL;
        for (unsigned i = 0; i < RX_SLOTS; ++i) {
            assembly_t *r = w->rx + i;
            if (!r->header.src) free_slot = r;
            else if (r->header.src == h->src) {
                ++same_peer;
                if (r->header.epoch == h->epoch &&
                    (r->header.flags & 3) == (h->flags & 3) &&
                    r->header.sequence == h->sequence)
                    a = r;
            }
        }
        if (!a) a = free_slot;
    } else for (unsigned i = 0; i < RX_SLOTS; ++i) {
        if (w->rx[i].header.src == h->src) {
            a = &w->rx[i];
            if ((a->header.flags & 3) != (h->flags & 3) ||
                h->sequence < a->header.sequence)
                return;
            /* Senders serialize fragmented messages per peer. A newer
             * sequence in this lane supersedes a lost CANCEL. Sequences
             * from different lanes are not comparable. */
            if (h->sequence > a->header.sequence) {
                net_record(&p->replay[h->flags & 3], a->header.sequence, false);
                net_release(w, a);
            }
            break;
        }
        if (!w->rx[i].header.src)
            a = &w->rx[i];
    }
    if (!a) {
        if (w->trace) ++w->trace->rx_assembly_busy;
        /* A zero bitmap is impossible after accepting a fragment. */
        if (p->status.compact)
            net_respond(w, h, WILL_WCP_WINDOW, 0);
        return;
    }
    if (!a->header.src) {
        a->header = *h;
        a->received = a->length = 0;
        a->feedback_quiet_limit = 0;
        a->feedback_seen = a->feedback_reason = 0;
        if (++w->stats.reassembly_used > w->stats.reassembly_peak)
            w->stats.reassembly_peak = w->stats.reassembly_used;
        if (compact && p->multi_fragment && same_peer + 1 > w->stats.multifrag_peer_peak)
            w->stats.multifrag_peer_peak = (uint8_t)(same_peer + 1);
    }
    size_t offset = (size_t)h->fragment * h->stride;
    if (a->header.type != h->type || a->header.transaction != h->transaction ||
        a->header.count != h->count || a->header.stride != h->stride ||
        ((a->header.flags ^ h->flags) & WILL_WCP_RELIABLE) ||
        ((a->received & bit(h->fragment)) &&
         ((h->fragment + 1 == h->count && a->length != offset + h->length) ||
          memcmp(a->data + offset, data, h->length)))) {
        net_record(&p->replay[h->flags & 3], h->sequence, false);
        net_respond(w, h, WILL_WCP_NACK, 0);
        net_release(w, a);
        return;
    }
    bool fresh = !(a->received & bit(h->fragment));
    if (fresh) {
        a->updated = w->now;
        p->status.seen_ms = w->now;
    }
    if (a->received & bit(h->fragment)) {
        ++w->stats.duplicates;
        if (w->trace) ++w->trace->rx_fragment_duplicate;
    } else if (w->trace) ++w->trace->rx_fragment_fresh;
    memcpy(a->data + offset, data, h->length);
    a->received |= bit(h->fragment);
    if (h->fragment + 1 == h->count)
        a->length = offset + h->length;
    if (fresh && compact)
        confirm_reply_fragment(w, p, h, data);
    if (a->received == full(h->count)) {
        deliver(w, p, h, a->data, a->length);
        net_release(w, a);
    } else if (p->status.compact) {
        if (w->feedback_priority && compact && w->config.secure && w->adaptive) {
            schedule_feedback(w, a, fresh);
            return;
        }
        /* An adaptive compact sender can send all <= 6 fragments without
         * a WINDOW. Give clean contiguous progress a short quiet interval
         * before reporting, to avoid sending a bitmap between its fragments.
         * Every extension consumes a previously unseen fragment, so a
         * duplicate flood cannot postpone the report. Gaps and multi-window
         * messages retain fast feedback; fixed retry budgets are unchanged. */
        bool contiguous = fresh && a->received == full(h->fragment + 1);
        if (compact && w->config.secure && w->adaptive && h->count <= 6 &&
            contiguous) {
            a->report_due = w->now + 8;
        } else {
            uint64_t due = w->now + (h->fragment + 1 == h->count ? 1 : 4);
            if (!a->report_due || due < a->report_due)
                a->report_due = due;
        }
    } else {
        a->report_due = 0;
        net_respond(w, h, WILL_WCP_WINDOW, a->received);
    }
}
