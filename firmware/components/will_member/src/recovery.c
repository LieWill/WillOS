#include "member_internal.h"

enum { TOKEN_BYTES = 4, ADMISSION_BYTES = 5 + WILL_NODE_MASK_BYTES };
enum { VIEW_BYTES = WILL_NODE_MASK_BYTES + 8 * WILL_WCP_MAX_NODES, SNAPSHOT_MAX = WILL_MEMBER_SNAPSHOT_MAX };
_Static_assert(WILL_MEMBER_LAYOUT_BYTES + TOKEN_BYTES + VIEW_BYTES + SNAPSHOT_MAX <=
                   WILL_WCP_MAX_MESSAGE,
               "VIEW exceeds WCP message capacity");
static const will_wcp_options_t request = {.priority = WILL_WCP_P0,
                                           .reliable = true};

void will_member_resync(will_member_t *members, uint8_t peer) {
    if (!members || peer == members->local || !will_member_bit(peer))
        return;
    member_link_t *link = &members->links[peer];
    members->view.synchronized &= ~link->bit;
    will_wcp_cancel(members->net, link->ticket);
    will_wcp_cancel(members->net, link->admission_ticket);
    link->retry = link->admission_retry = 0;
}
bool will_member_bind_layout(will_member_t *members,
                             const uint8_t layout[WILL_MEMBER_LAYOUT_BYTES]) {
    if (!members || !layout || layout[0])
        return false;
    if (members->layout_bound)
        return !memcmp(members->layout, layout, sizeof(members->layout));
    if (members->view.version)
        return false;
    memcpy(members->layout, layout, sizeof(members->layout));
    members->layout_bound = true;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        will_member_resync(members, id);
    members->next_request = 0;
    return true;
}
static void delivered(will_wcp_status_t status, void *ctx) {
    member_link_t *link = ctx;
    will_member_t *members = link->owner;
    link->ticket = 0;
    if (status == WILL_WCP_OK && link->version == members->view.version) {
        members->view.synchronized |= link->bit;
        link->confirmed_token = link->snapshot_token;
        link->confirmed_version = link->version;
        /* A fresh token always requires a new announcement, even if no other
           node observed the transient removal from the eligible set. */
        link->admission_acked = 0;
        will_wcp_cancel(members->net, link->admission_ticket);
        link->admission_retry = 0;
    } else {
        members->stats.fallback += link->diff;
        link->base.size = 0;
        link->retry = members->now + 50;
    }
}
static void requested(will_wcp_status_t status, void *ctx) {
    (void)status;
    ((member_link_t *)ctx)->ticket = 0;
}
static bool needs_view(const will_member_t *m) {
    uint8_t id = m->view.master;
    return !(m->view.synchronized & will_member_bit(id)) ||
           !will_member_matches(m, id, m->view.version);
}

static bool can_announce(const will_member_t *m, const member_link_t *link) {
    return m->view.policy == WILL_MEMBER_QUORUM &&
           (m->view.reachable & link->bit) &&
           link->confirmed_token && link->confirmed_version == m->view.version;
}

static void admission_delivered(will_wcp_status_t status, void *ctx) {
    member_link_t *link = ctx;
    link->admission_ticket = 0;
    if (status == WILL_WCP_OK)
        link->admission_acked = link->admission_sent;
    else
        link->admission_retry = link->owner->now + 50;
}

static void announce(will_member_t *m, size_t prefix) {
    if (m->view.policy != WILL_MEMBER_QUORUM)
        return;
    will_node_mask_t mask = member_confirmed(m);
    if (!m->admission_serial || mask != m->announced) {
        if (m->admission_serial == UINT32_MAX)
            return; // never reuse a serial with different contents
        ++m->admission_serial;
        m->announced = mask;
    }
    will_wcp_options_t options = request;
    options.transaction = m->view.version;
    uint8_t data[WILL_MEMBER_LAYOUT_BYTES + TOKEN_BYTES + ADMISSION_BYTES] = {0};
    memcpy(data, m->layout, prefix);
    uint8_t *body = data + prefix + TOKEN_BYTES;
    will_wcp_write_le(body + 1, mask, WILL_NODE_MASK_BYTES);
    will_wcp_write_le(body + 1 + WILL_NODE_MASK_BYTES, m->admission_serial, 4);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        member_link_t *link = &m->links[id];
        if (!can_announce(m, link))
            continue;
        if (link->admission_ticket && link->admission_sent != m->admission_serial) {
            will_wcp_cancel(m->net, link->admission_ticket);
            link->admission_retry = 0;
        }
        if (link->admission_ticket || link->admission_acked == m->admission_serial ||
            m->now < link->admission_retry)
            continue;
        will_wcp_write_le(data + prefix, link->confirmed_token, TOKEN_BYTES);
        link->admission_sent = m->admission_serial;
        if (will_wcp_send(m->net, id, WILL_WCP_VIEW, data,
                          prefix + TOKEN_BYTES + ADMISSION_BYTES, &options,
                          admission_delivered, link, &link->admission_ticket) != WILL_WCP_OK)
            link->admission_retry = m->now + 50;
    }
}

uint64_t will_member_deadline(const will_member_t *m) {
    if (!m)
        return UINT64_MAX;
    const will_member_view_t *v = &m->view;
    if (m->local != v->master)
        return needs_view(m) && !m->links[v->master].ticket &&
               (v->reachable & will_member_bit(v->master)) ?
               m->next_request : UINT64_MAX;
    if (!v->version || (v->policy == WILL_MEMBER_ALL && v->reachable != v->roster))
        return UINT64_MAX;
    uint64_t next = UINT64_MAX;
    bool changed = v->policy == WILL_MEMBER_QUORUM &&
                   m->announced != member_confirmed(m) &&
                   m->admission_serial < UINT32_MAX;
    if (changed)
        return 0;
    for (unsigned i = 1; i <= WILL_WCP_MAX_NODES; ++i) {
        const member_link_t *l = &m->links[i];
        if (can_announce(m, l) && !l->admission_ticket &&
            l->admission_acked != m->admission_serial && l->admission_retry < next)
            next = l->admission_retry;
        if (i != m->local && (v->reachable & ~v->synchronized & l->bit) &&
            !l->ticket && l->retry < next)
            next = l->retry;
    }
    return next;
}

static void remember(member_base_t *b, const uint8_t *body, size_t size,
                     uint32_t version, bool diff) {
    if (size > sizeof(b->body)) {
        b->size = 0; // Full-view fallback keeps per-peer baseline bounded.
        return;
    }
    memcpy(b->body, body, size);
    b->version = version;
    b->size = size;
    b->serial = diff ? b->serial + 1 : 1;
}

/* A zero roster selects a sorted list of (offset16, value8) changes.
 * The reliable ticket fences reuse of the speculative base until ACK. */
static size_t delta(const member_base_t *b, const uint8_t *body, size_t size,
                    uint32_t version, uint8_t *out) {
    if (b->size != size || version < b->version || version - b->version > 4 ||
        b->serial == UINT32_MAX)
        return 0;
    out[0] = 0;
    will_wcp_write_le(out + 1, b->version, 4);
    will_wcp_write_le(out + 5, b->serial, 4);
    size_t used = 9;
    for (size_t i = 0; i < size; ++i) {
        if (body[i] == b->body[i])
            continue;
        if (used + 3 >= size)
            return 0;
        will_wcp_write_le(out + used, i, 2);
        out[used + 2] = body[i];
        used += 3;
    }
    return used;
}

void member_recover(will_member_t *members) {
    will_member_view_t *view = &members->view;
    size_t prefix = members->layout_bound ? WILL_MEMBER_LAYOUT_BYTES : 0;
    if (members->local != view->master) {
        member_link_t *master = &members->links[view->master];
        if (!master->ticket && (view->reachable & will_member_bit(view->master)) &&
            needs_view(members) &&
            members->now >= members->next_request) {
            will_wcp_send(members->net, view->master, WILL_WCP_VIEW,
                          members->layout, prefix, &request, requested,
                          master, &master->ticket);
            members->next_request = members->now + 500;
        }
        return;
    }
    if (view->version)
        announce(members, prefix);
    bool quorum = view->policy == WILL_MEMBER_QUORUM;
    if ((quorum && members->snapshot_serial == UINT32_MAX) ||
        (view->policy == WILL_MEMBER_ALL && view->reachable != view->roster) ||
        !(view->reachable & ~view->synchronized) ||
        !view->version)
        return;
    /* A large production VIEW needs a temporary heap buffer. Do not allocate
     * it on every poll while links are in flight or backing off. */
    bool due = false;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        member_link_t *link = &members->links[id];
        if (id != members->local && (view->reachable & link->bit) &&
            !(view->synchronized & link->bit) && !link->ticket &&
            members->now >= link->retry) {
            due = true;
            break;
        }
    }
    if (!due)
        return;
    const size_t capacity = WILL_MEMBER_LAYOUT_BYTES + TOKEN_BYTES + VIEW_BYTES + SNAPSHOT_MAX;
    uint8_t *data = calloc(1, capacity);
    if (!data) {
        for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
            member_link_t *link = &members->links[id];
            if (id != members->local && (view->reachable & link->bit) &&
                !(view->synchronized & link->bit) && !link->ticket &&
                members->now >= link->retry)
                link->retry = members->now + 50;
        }
        return;
    }
    memcpy(data, members->layout, prefix);
    size_t body_offset = prefix + (quorum ? TOKEN_BYTES : 0);
    uint8_t *body = data + body_offset;
    will_wcp_write_le(body, view->roster, WILL_NODE_MASK_BYTES);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        will_wcp_write_le(body + WILL_NODE_MASK_BYTES + (id - 1) * 8, view->epoch[id], 8);
    size_t length =
        members->hooks.snapshot
            ? members->hooks.snapshot(members->hooks.ctx, body + VIEW_BYTES,
                                      SNAPSHOT_MAX)
            : 0;
    if (length > SNAPSHOT_MAX) {
        free(data);
        return;
    }
    will_wcp_options_t options = request;
    options.transaction = view->version;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        member_link_t *link = &members->links[id];
        if (!(view->reachable & link->bit) || (view->synchronized & link->bit) ||
            link->ticket || members->now < link->retry || id == members->local)
            continue;
        link->version = view->version;
        uint8_t patch[WILL_MEMBER_LAYOUT_BYTES + TOKEN_BYTES + sizeof(link->base.body)];
        size_t size = VIEW_BYTES + length;
        if (quorum) {
            if (members->snapshot_serial == UINT32_MAX)
                break;
            link->snapshot_token = ++members->snapshot_serial;
            will_wcp_write_le(data + prefix, link->snapshot_token, TOKEN_BYTES);
        }
        memcpy(patch, data, body_offset);
        size_t n = prefix ? delta(&link->base, body, size, view->version, patch + body_offset) : 0;
        size_t sent = body_offset + (n ? n : size);
        if (will_wcp_send(members->net, id, WILL_WCP_VIEW, n ? patch : data,
                          sent, &options, delivered, link, &link->ticket) != WILL_WCP_OK) {
            link->retry = members->now + 50;
            continue;
        }
        link->diff = n != 0;
        remember(&link->base, body, size, view->version, link->diff);
        members->stats.bytes += sent;
        members->stats.diff += link->diff;
        members->stats.full += !link->diff;
    }
    free(data);
}
bool member_receive(will_wcp_t *net, const will_wcp_message_t *msg, void *ctx) {
    will_member_t *members = ctx;
    will_member_view_t *view = &members->view;
    size_t prefix = members->layout_bound ? WILL_MEMBER_LAYOUT_BYTES : 0;
    if (prefix && (msg->length < prefix ||
                   memcmp(msg->data, members->layout, prefix)))
        return false;
    if (members->local == view->master) {
        if (msg->length != prefix || msg->transaction ||
            !(view->roster & will_member_bit(msg->peer)))
            return false;
        if (!members->links[msg->peer].ticket)
            will_member_resync(members, msg->peer);
        return true;
    }
    size_t length = msg->length - prefix;
    if (msg->peer != view->master || !length ||
        (msg->transaction >> 16) != view->leader.term - 1 ||
        length > TOKEN_BYTES + VIEW_BYTES + SNAPSHOT_MAX || !msg->transaction)
        return false;
    const uint8_t *body = msg->data + prefix;
    member_link_t *master = &members->links[view->master];
    uint32_t token = 0;
    if (view->policy == WILL_MEMBER_QUORUM) {
        if (length <= TOKEN_BYTES)
            return false;
        token = will_wcp_read_le(body, TOKEN_BYTES);
        if (!token)
            return false;
        body += TOKEN_BYTES;
        length -= TOKEN_BYTES;
        if (length == ADMISSION_BYTES && !body[0]) {
            will_node_mask_t mask = will_wcp_read_le(body + 1, WILL_NODE_MASK_BYTES);
            uint32_t serial = will_wcp_read_le(body + 1 + WILL_NODE_MASK_BYTES, 4);
            if (token != master->snapshot_token ||
                !(view->synchronized & will_member_bit(view->master)) ||
                !will_member_matches(members, msg->peer, msg->transaction) ||
                !serial || (mask & ~view->roster))
                return false;
            if (serial >= members->received_serial) {
                members->received_serial = serial;
                members->admitted = mask;
            }
            return true;
        }
    }
    if (length > VIEW_BYTES + SNAPSHOT_MAX)
        return false;
    member_base_t *base = &master->base;
    uint8_t decoded[sizeof(base->body)];
    bool diff = !body[0];
    if (diff) {
        if (!prefix || !base->size || length < 9 || length >= base->size ||
            (length - 9) % 3 || will_wcp_read_le(body + 1, 4) != base->version ||
            will_wcp_read_le(body + 5, 4) != base->serial ||
            msg->transaction - base->version > 4)
            return false;
        memcpy(decoded, base->body, base->size);
        unsigned last = 0;
        for (size_t pos = 9; pos < length; pos += 3) {
            unsigned offset = will_wcp_read_le(body + pos, 2);
            if (offset <= last || offset >= base->size)
                return false;
            decoded[offset] = body[pos + 2];
            last = offset;
        }
        body = decoded;
        length = base->size;
    }
    if (length < VIEW_BYTES || will_wcp_read_le(body,WILL_NODE_MASK_BYTES) != view->roster)
        return false;
    will_member_view_t next = *view;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        next.epoch[id] = will_wcp_read_le(body + WILL_NODE_MASK_BYTES + (id - 1) * 8, 8);
        if (!!next.epoch[id] != !!(view->roster & will_member_bit(id)) &&
            (next.epoch[id] || view->policy != WILL_MEMBER_QUORUM))
            return false;
    }
    will_wcp_node_status_t status;
    if (!will_wcp_node_status(net, msg->peer, &status) ||
        status.epoch != next.epoch[msg->peer] ||
        next.epoch[members->local] != will_wcp_epoch(net) ||
        (status.epoch == view->epoch[msg->peer] &&
         msg->transaction < view->version))
        return false;
    if (status.epoch == view->epoch[msg->peer] &&
        msg->transaction == view->version &&
        (memcmp(next.epoch, view->epoch, sizeof(next.epoch)) ||
         (token && token <= master->snapshot_token)))
        return false;
    next.version = msg->transaction;
    next.synchronized =
        will_member_bit(view->master) | will_member_bit(members->local);
    size_t size = length - VIEW_BYTES;
    if (members->hooks.restore
            ? !members->hooks.restore(members->hooks.ctx,
                                      body + VIEW_BYTES, size)
            : size != 0)
        return false;
    remember(base, body, length, next.version, diff);
    if (view->policy == WILL_MEMBER_QUORUM) {
        // Do not admit even this replica until the leader confirms this exact
        // snapshot. A late announcement for a previous token cannot reopen it.
        master->snapshot_token = token;
        members->admitted = 0;
        members->received_serial = 0;
    }
    *view = next;
    /* A pushed snapshot can overtake our queued recovery request. Sending
     * it after the snapshot ACK would invalidate the first transaction. */
    will_wcp_cancel(net, members->links[view->master].ticket);
    return true;
}
