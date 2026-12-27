#include "member_internal.h"

void member_join(will_member_t *members, uint8_t id, uint64_t epoch) {
    will_member_view_t *view = &members->view;
    if (view->epoch[id] == epoch)
        return;
    if ((uint16_t)view->version == UINT16_MAX) {
        view->synchronized = 0;
        return;
    }
    view->epoch[id] = epoch;
    members->links[id].base.size = 0;
    ++view->version;
    view->synchronized = will_member_bit(members->local);
    for (uint8_t peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer)
        will_member_resync(members, peer);
}
