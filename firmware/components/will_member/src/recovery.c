#include "member_internal.h"

enum { VIEW_BYTES = 1 + 8 * WILL_WCP_MAX_NODES, SNAPSHOT_MAX = WILL_MEMBER_SNAPSHOT_MAX };
_Static_assert(WILL_MEMBER_LAYOUT_BYTES + VIEW_BYTES + SNAPSHOT_MAX <=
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
    link->retry = 0;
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
    if (status == WILL_WCP_OK && link->version == members->view.version)
        members->view.synchronized |= link->bit;
    else
        link->retry = members->now + 50;
}
static void requested(will_wcp_status_t status, void *ctx) {
    (void)status;
    ((member_link_t *)ctx)->ticket = 0;
}
void member_recover(will_member_t *members) {
    will_member_view_t *view = &members->view;
    size_t prefix = members->layout_bound ? WILL_MEMBER_LAYOUT_BYTES : 0;
    if (members->local != view->master) {
        member_link_t *master = &members->links[view->master];
        if (!master->ticket && (view->reachable & will_member_bit(view->master)) &&
            !will_member_ready(members) &&
            members->now >= members->next_request) {
            will_wcp_send(members->net, view->master, WILL_WCP_VIEW,
                          members->layout, prefix, &request, requested,
                          master, &master->ticket);
            members->next_request = members->now + 500;
        }
        return;
    }
    if (view->reachable != view->roster || view->synchronized == view->roster ||
        !view->version)
        return;
    uint8_t data[WILL_MEMBER_LAYOUT_BYTES + VIEW_BYTES + SNAPSHOT_MAX] = {0};
    memcpy(data, members->layout, prefix);
    uint8_t *body = data + prefix;
    body[0] = view->roster;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        will_wcp_write_le(body + 1 + (id - 1) * 8, view->epoch[id], 8);
    size_t length =
        members->hooks.snapshot
            ? members->hooks.snapshot(members->hooks.ctx, body + VIEW_BYTES,
                                      SNAPSHOT_MAX)
            : 0;
    if (length > SNAPSHOT_MAX)
        return;
    will_wcp_options_t options = request;
    options.transaction = view->version;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        member_link_t *link = &members->links[id];
        if (!(view->roster & link->bit) || (view->synchronized & link->bit) ||
            link->ticket || members->now < link->retry || id == members->local)
            continue;
        link->version = view->version;
        will_wcp_send(members->net, id, WILL_WCP_VIEW, data,
                      prefix + VIEW_BYTES + length, &options, delivered, link,
                      &link->ticket);
    }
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
    if (msg->peer != view->master || length < VIEW_BYTES ||
        length > VIEW_BYTES + SNAPSHOT_MAX || !msg->transaction)
        return false;
    const uint8_t *body = msg->data + prefix;
    if (body[0] != view->roster)
        return false;
    will_member_view_t next = *view;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        next.epoch[id] = will_wcp_read_le(body + 1 + (id - 1) * 8, 8);
        if (!!next.epoch[id] != !!(view->roster & will_member_bit(id)))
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
        memcmp(next.epoch, view->epoch, sizeof(next.epoch)))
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
    *view = next;
    /* A pushed snapshot can overtake our queued recovery request. Sending
     * it after the snapshot ACK would invalidate the first transaction. */
    will_wcp_cancel(net, members->links[view->master].ticket);
    return true;
}
