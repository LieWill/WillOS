#include "member_internal.h"

bool will_member_configure_mesh(will_wcp_config_t *config, uint8_t master,
                                will_node_mask_t roster) {
    if (!config || (roster & ~((1u << WILL_WCP_MAX_NODES)-1u)) || !config->secure ||
        config->peer_count >= WILL_WCP_MAX_NODES ||
        !(roster & will_member_bit(master)) ||
        !(roster & will_member_bit(config->local_id)) ||
        roster == will_member_bit(master))
        return false;
    bool leader = config->local_id == master;
    will_node_mask_t required = roster & ~will_member_bit(config->local_id);
    for (size_t index = 0; index < config->peer_count; ++index) {
        will_node_mask_t bit = will_member_bit(config->peers[index].id);
        if (!(required & bit))
            return false;
        required &= ~bit;
    }
    if (required)
        return false;
    config->role = leader ? WILL_WCP_ROLE_COORDINATOR : WILL_WCP_ROLE_WORKER;
    /* Keep the reference identity even if this node opts out of active
     * sampling. The leader must continue answering legacy clock consumers. */
    config->time_reference = master;
    for (size_t index = 0; index < config->peer_count; ++index)
        config->peers[index].role = config->peers[index].id == master
                                        ? WILL_WCP_ROLE_COORDINATOR
                                        : WILL_WCP_ROLE_WORKER;
    return true;
}

will_node_mask_t will_member_bit(uint8_t id) {
    return id && id <= WILL_WCP_MAX_NODES ? 1u << (id - 1) : 0;
}

bool will_member_matches(const will_member_t *members, uint8_t peer,
                         uint32_t version) {
    if (!members || !version || members->view.version != version ||
        !(members->view.roster & will_member_bit(peer)))
        return false;
    will_wcp_node_status_t status;
    return will_wcp_node_status(members->net, peer, &status) && status.online &&
           status.epoch == members->view.epoch[peer];
}
