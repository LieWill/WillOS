#include "net_internal.h"

will_wcp_status_t net_emit(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data) {
    uint8_t frame[sizeof(w->expanded)], tag[32];
    h->src = w->config.local_id;
    h->dst = peer->config.id;
    h->epoch = w->config.epoch;
    if (w->config.secure)
        h->flags |= WILL_WCP_AUTH;
    size_t length = WILL_WCP_HEADER + h->length;
    bool compact = peer->status.compact && peer->status.online &&
                   h->target_epoch == peer->status.epoch &&
                   h->type != WILL_WCP_JOIN && h->type != WILL_WCP_JOIN_REPLY;
    if (!(compact ? will_wcp_encode_compact_header(frame, sizeof(frame), h)
                  : will_wcp_encode(frame, sizeof(frame), h)))
        return WILL_WCP_INVALID;
    if (h->length)
        memcpy(frame + WILL_WCP_HEADER, data, h->length);
    if (w->config.secure) {
        if (!w->config.transport.hmac(w->config.transport.ctx, peer->key,
                                      sizeof(peer->key), frame, length, tag))
            return WILL_WCP_IO;
        memcpy(frame + length, tag, WILL_WCP_TAG);
        length += WILL_WCP_TAG;
    }
    if (compact)
        length = will_wcp_compact(frame, length, h);
    if (length > w->frame_limit)
        return WILL_WCP_INVALID;
    will_wcp_status_t result = w->config.transport.send(
        w->config.transport.ctx, peer->config.mac, frame, length);
    if (result == WILL_WCP_OK) {
        if (frame[0] == WILL_WCP_SHORT)
            ++w->stats.compact_tx;
        if (h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK ||
            h->type == WILL_WCP_WINDOW)
            peer->last_activity_tx = w->now;
        ++w->stats.tx_frames;
        w->stats.tx_bytes += length;
    } else if (result != WILL_WCP_BUSY) {
        ++w->stats.tx_errors;
    }
    return result;
}

bool net_control(will_wcp_t *w, uint8_t dst, uint8_t type, uint64_t target,
                 uint32_t transaction, const uint8_t *data, uint8_t length) {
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
    if (w->control_count == CONTROL_SLOTS || w->control_sequence == UINT32_MAX)
        return false;
    control_t *c =
        &w->control[(w->control_cursor + w->control_count++) % CONTROL_SLOTS];
    *c = (control_t){.dst = dst,
                     .type = type,
                     .target = target,
                     .sequence = ++w->control_sequence,
                     .transaction = transaction,
                     .length = length};
    if (length)
        memcpy(c->data, data, length);
    return true;
}

net_send_step_t net_send_control(will_wcp_t *w) {
    if (!w->control_count)
        return NET_SEND_NONE;
    control_t *c = &w->control[w->control_cursor];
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
    if (status == WILL_WCP_OK && c->type == WILL_WCP_TIME && !c->data[0])
        peer->time_sent = w->now;
    w->control_cursor = (w->control_cursor + 1) % CONTROL_SLOTS;
    --w->control_count;
    return NET_SEND_PROGRESS;
}

void will_wcp_receive(will_wcp_t *w, const uint8_t mac[6], const uint8_t *frame,
                      size_t length) {
    if (!w || !w->running || !mac)
        return;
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
        size_t signed_length = length - WILL_WCP_TAG;
        if (!w->config.transport.hmac(w->config.transport.ctx, p->key,
                                      sizeof(p->key), frame, signed_length,
                                      tag)) {
            ++w->stats.auth_failed;
            return;
        }
        for (unsigned i = 0; i < WILL_WCP_TAG; ++i)
            diff |= tag[i] ^ frame[signed_length + i];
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
            will_wcp_write_le(reply, w->frame_limit, 2);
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
        if (remote > WILL_WCP_MAX_FRAME || remote < 250)
            return;
        p->status.frame_limit = remote < w->frame_limit ? remote : w->frame_limit;
        p->status.compact = w->config.secure && p->status.frame_limit > 250;
        if (h.epoch != p->status.epoch) {
            net_lose_peer(w, p);
            memset(p->replay, 0, sizeof(p->replay));
            p->status.epoch = h.epoch;
            p->heartbeat_rx = 0;
        }
        if (h.sequence > p->heartbeat_rx)
            p->heartbeat_rx = h.sequence;
        p->challenge = 0;
        p->status.online = true;
        p->status.seen_ms = w->now;
        return;
    }
    if (!p->status.online || p->status.epoch != h.epoch) {
        ++w->stats.invalid;
        return;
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
