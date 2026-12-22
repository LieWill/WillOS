#include "net_internal.h"

void net_release(will_wcp_t *w, assembly_t *a) {
    a->report_due = 0;
    a->header.src = 0;
    --w->stats.reassembly_used;
}

void net_respond(will_wcp_t *w, const will_wcp_header_t *h, uint8_t type,
                 uint64_t received) {
    uint8_t data[9] = {h->flags & 3};
    will_wcp_write_le(data + 1, received, 8);
    net_control(w, h->src, type, h->epoch, h->sequence, data,
                type == WILL_WCP_WINDOW ? 9 : 1);
}

static void deliver(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                    const uint8_t *data, size_t length) {
    will_wcp_message_t msg = {.peer = h->src,
                              .type = h->type,
                              .transaction = h->transaction,
                              .data = data,
                              .length = length};
    w->implicit_ack = false;
    bool accepted = w->handlers[h->type].fn &&
                    w->handlers[h->type].fn(w, &msg, w->handlers[h->type].ctx);
    if (h->flags & WILL_WCP_RELIABLE) {
        net_record(&p->replay[h->flags & 3], h->sequence, accepted);
        if (accepted && w->implicit_ack)
            return;
        net_respond(w, h, accepted ? WILL_WCP_ACK : WILL_WCP_NACK, 0);
    }
}

void net_application(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                     const uint8_t *data) {
    if (!w->config.secure && h->type >= WILL_WCP_PAGE_REQ &&
        (h->type <= WILL_WCP_TASK_RESULT || h->type >= WILL_WCP_VIEW)) {
        ++w->stats.auth_failed;
        return;
    }
    if (h->flags & WILL_WCP_RELIABLE) {
        int result = net_replay_result(&p->replay[h->flags & 3], h->sequence);
        if (result) {
            ++w->stats.duplicates;
            net_respond(w, h, result > 0 ? WILL_WCP_ACK : WILL_WCP_NACK, 0);
            return;
        }
    }
    if (h->count == 1) {
        if (h->flags & WILL_WCP_RELIABLE)
            p->status.seen_ms = w->now;
        deliver(w, p, h, data, h->length);
        return;
    }
    assembly_t *a = NULL;
    for (unsigned i = 0; i < RX_SLOTS; ++i) {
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
        /* A zero bitmap is impossible after accepting a fragment. */
        if (p->status.compact)
            net_respond(w, h, WILL_WCP_WINDOW, 0);
        return;
    }
    if (!a->header.src) {
        a->header = *h;
        a->received = a->length = 0;
        if (++w->stats.reassembly_used > w->stats.reassembly_peak)
            w->stats.reassembly_peak = w->stats.reassembly_used;
    }
    size_t offset = (size_t)h->fragment * h->stride;
    if (a->header.type != h->type || a->header.transaction != h->transaction ||
        a->header.count != h->count || a->header.stride != h->stride ||
        ((a->received & bit(h->fragment)) &&
         ((h->fragment + 1 == h->count && a->length != offset + h->length) ||
          memcmp(a->data + offset, data, h->length)))) {
        net_record(&p->replay[h->flags & 3], h->sequence, false);
        net_respond(w, h, WILL_WCP_NACK, 0);
        net_release(w, a);
        return;
    }
    if (!(a->received & bit(h->fragment))) {
        a->updated = w->now;
        p->status.seen_ms = w->now;
    }
    if (a->received & bit(h->fragment))
        ++w->stats.duplicates;
    memcpy(a->data + offset, data, h->length);
    a->received |= bit(h->fragment);
    if (h->fragment + 1 == h->count)
        a->length = offset + h->length;
    if (a->received == full(h->count)) {
        deliver(w, p, h, a->data, a->length);
        net_release(w, a);
    } else if (p->status.compact) {
        /* Allow reordered fragments in the same RX batch to close gaps. */
        uint64_t due = w->now + (h->fragment + 1 == h->count ? 1 : 4);
        if (!a->report_due || due < a->report_due)
            a->report_due = due;
    } else {
        a->report_due = 0;
        net_respond(w, h, WILL_WCP_WINDOW, a->received);
    }
}
