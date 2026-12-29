#include "member_internal.h"

will_member_t *will_member_create(will_wcp_t *net, uint8_t master,
                                  will_node_mask_t roster, will_member_hooks_t hooks) {
    uint8_t local = will_wcp_local_id(net);
    if ((roster & ~((1u << WILL_WCP_MAX_NODES)-1u)) || !will_wcp_secure(net) || !(roster & will_member_bit(local)) ||
        !(roster & will_member_bit(master)) ||
        roster == will_member_bit(master))
        return NULL;
    will_member_t *members = calloc(1, sizeof(*members));
    if (!members)
        return NULL;
    members->net = net;
    members->local = local;
    members->hooks = hooks;
    members->view.master = master;
    members->view.leader = (will_leader_t){1, master};
    members->view.roster = roster;
    members->view.epoch[local] = will_wcp_epoch(net);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        will_node_mask_t bit = will_member_bit(id);
        members->links[id] = (member_link_t){.bit = bit, .owner = members};
        will_wcp_node_status_t status;
        if ((roster & bit) && id != local &&
            !will_wcp_node_status(net, id, &status)) {
            free(members);
            return NULL;
        }
    }
    if (!will_wcp_register(net, WILL_WCP_VIEW, member_receive, members)) {
        free(members);
        return NULL;
    }
    return members;
}
void will_member_destroy(will_member_t *members) {
    if (!members)
        return;
    will_wcp_register(members->net, WILL_WCP_VIEW, NULL, NULL);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        will_wcp_cancel(members->net, members->links[id].ticket);
        will_wcp_cancel(members->net, members->links[id].admission_ticket);
    }
    free(members);
}
void will_member_poll(will_member_t *members, uint64_t now) {
    if (!members || now < members->now)
        return;
    members->now = now;
    member_heartbeat(members);
    member_recover(members);
    if (members->hooks.changed &&
        memcmp(&members->reported, &members->view, sizeof(members->view))) {
        members->reported = members->view;
        members->hooks.changed(members->hooks.ctx, &members->view);
    }
}
