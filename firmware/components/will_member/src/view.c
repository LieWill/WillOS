#include "member_internal.h"

const will_member_view_t *will_member_view(const will_member_t *members) {
    return members ? &members->view : NULL;
}
bool will_member_ready(const will_member_t *members) {
    if (!members || !members->view.version ||
        !will_wcp_frame_limit(members->net))
        return false;
    const will_member_view_t *view = &members->view;
    if (members->local != view->master)
        return (view->synchronized & will_member_bit(view->master)) &&
               will_member_matches(members, view->master, view->version);
    if (view->synchronized != view->roster)
        return false;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (id != members->local && (view->roster & will_member_bit(id)) &&
            !will_member_matches(members, id, view->version))
            return false;
    return true;
}
