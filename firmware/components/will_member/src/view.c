#include "member_internal.h"

const will_member_view_t *will_member_view(const will_member_t *members) {
    return members ? &members->view : NULL;
}
uint8_t will_member_participants(const will_member_t *m) {
    if (!m || !m->view.version || !will_wcp_frame_limit(m->net))
        return 0;
    const will_member_view_t *v = &m->view;
    if (!(v->synchronized & will_member_bit(v->master)))
        return 0;
    uint8_t mask = (m->local == v->master ? v->synchronized : v->reachable) & v->roster;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (id != m->local && (mask & will_member_bit(id)) &&
            !will_member_matches(m, id, v->version))
            mask &= ~will_member_bit(id);
    return mask;
}

bool will_member_ready(const will_member_t *m) {
    uint8_t mask = will_member_participants(m);
    if (!mask || !(mask & will_member_bit(m->view.master)))
        return false;
    if (m->view.policy == WILL_MEMBER_QUORUM)
        return 2 * __builtin_popcount(mask) > __builtin_popcount(m->view.roster);
    return m->local != m->view.master || mask == m->view.roster;
}

bool will_member_set_policy(will_member_t *m, will_member_policy_t policy) {
    if (!m || (policy != WILL_MEMBER_ALL && policy != WILL_MEMBER_QUORUM))
        return false;
    m->view.policy = policy;
    return true;
}

bool will_member_set_leader(will_member_t *m, will_leader_t next) {
    if (!m || !(m->view.roster & will_member_bit(next.leader_id)) ||
        next.term < m->view.leader.term || next.term > 65536)
        return false;
    if (next.term == m->view.leader.term)
        return next.leader_id == m->view.master;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        will_member_resync(m, id);
        m->links[id].base.size = 0;
    }
    m->view.leader = next;
    m->view.master = next.leader_id;
    m->view.version = ((next.term - 1) << 16) | 1;
    m->view.synchronized = m->local == next.leader_id ? will_member_bit(m->local) : 0;
    m->next_request = 0;
    return true;
}

void will_member_stats(const will_member_t *m, will_member_stats_t *out) {
    if (out)
        *out = m ? m->stats : (will_member_stats_t){0};
}
