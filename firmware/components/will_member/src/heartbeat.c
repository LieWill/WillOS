#include "member_internal.h"

void member_heartbeat(will_member_t *members) {
    will_member_view_t *view = &members->view;
    view->reachable = will_member_bit(members->local);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        will_node_mask_t bit = will_member_bit(id);
        if (id == members->local || !(view->roster & bit))
            continue;
        will_wcp_node_status_t status;
        if (!will_wcp_node_status(members->net, id, &status) ||
            !status.online) {
            view->synchronized &= ~bit;
            continue;
        }
        view->reachable |= bit;
        if (members->local == view->master)
            member_join(members, id, status.epoch);
        else if (id == view->master && status.epoch != view->epoch[id])
            view->synchronized = 0;
    }
}
