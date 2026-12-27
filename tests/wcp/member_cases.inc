static void test_quorum(void) {
    size = 3;
    master = 2;
    isolated = 3;
    for (uint8_t id = 1; id <= size; ++id) {
        address_node(id, 1);
        assert(will_txn_set_policy(nodes[id].txn, WILL_MEMBER_QUORUM));
    }
    advance(750);
    assert(will_txn_participants(nodes[master].txn) == 3);
    assert(!will_txn_ready(nodes[3].txn));
    assert(will_txn_begin(nodes[master].txn, 3, 1, 0, 200) == WILL_WCP_OK);
    assert(!will_txn_set_leader(nodes[master].txn, (will_leader_t){2, 2}));
    advance(200);
    assert(will_txn_state(nodes[master].txn) == WILL_TXN_COMMITTED);
    isolated = 0;
    advance(1000);
    check_cluster(1, 1);
}

static void test_term(void) {
    size = 3;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id) {
        start_node(id, 1, false);
        will_txn_config_t config = {.master = master, .roster = 7};
        nodes[id].txn = will_txn_create(nodes[id].wcp, &config);
        nodes[id].addresses = will_gaddr_create(nodes[id].wcp, nodes[id].txn, 0x10000000, 4096);
        assert(nodes[id].addresses);
    }
    advance(750);
    check_cluster(0, 0);
    will_page_entry_t old, current;
    will_gaddr_space_t *client = nodes[3].addresses;
    assert(will_gaddr_query(client, 3, &old) == WILL_OK);
    for (uint8_t id = 1; id <= size; ++id) {
        assert(will_txn_set_leader(nodes[id].txn, (will_leader_t){2, 1}));
        assert(!will_txn_set_leader(nodes[id].txn, (will_leader_t){1, 2}));
        assert(!will_txn_set_leader(nodes[id].txn, (will_leader_t){2, 2}));
    }
    master = 1;
    advance(850);
    check_cluster(0, 0);
    address_result_t report = {0};
    assert(will_gaddr_request(client, 3, true, &old, 300, address_done, &report) == WILL_ERR_STALE);
    assert(will_gaddr_query(client, 3, &current) == WILL_OK);
    assert(current.leader.term == 2 && current.leader.leader_id == 1);
    assert(will_gaddr_request(client, 3, true, &current, 300, address_done, &report) == WILL_OK);
    advance(350);
    assert(report.calls == 1 && report.status == WILL_OK);
    check_cluster(3, 1);
}

static void test_view_diff(void) {
    size = 3;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id)
        address_node(id, 1);
    advance(750);
    check_cluster(0, 0);
    will_txn_t *leader = nodes[master].txn;
    assert(will_txn_begin(leader, 3, 1, 0, 200) == WILL_WCP_OK);
    advance(250);
    will_member_stats_t first, reconnect, reboot;
    will_txn_sync_stats(leader, &first);
    isolated = 3;
    advance(650);
    isolated = 0;
    advance(850);
    check_cluster(1, 1);
    will_txn_sync_stats(leader, &reconnect);
    assert(reconnect.diff > first.diff && reconnect.full == first.full);
    assert(reconnect.bytes - first.bytes < first.bytes / first.full);
    address_node(3, 2);
    advance(900);
    check_cluster(1, 1);
    will_txn_sync_stats(leader, &reboot);
    assert(reboot.full > reconnect.full);
}

static void test_quorum_view_confirmation(void) {
    size = 3;
    master = 1;
    block_view_to = 3;
    for (uint8_t id = 1; id <= size; ++id) {
        address_node(id, 1);
        assert(will_txn_set_policy(nodes[id].txn, WILL_MEMBER_QUORUM));
    }
    advance(1000);
    will_wcp_node_status_t node;
    assert(will_wcp_node_status(nodes[2].wcp, 3, &node));
    assert(node.online && node.epoch == 1);
    assert(will_txn_view(nodes[2].txn)->epoch[3] == 1);
    assert(will_txn_participants(nodes[2].txn) == 3);
    assert(!will_txn_ready(nodes[3].txn));
    block_view_to = 0;
    advance(1200);
    assert(will_txn_participants(nodes[1].txn) == 7);
    assert(will_txn_participants(nodes[2].txn) == 7);
    assert(will_txn_participants(nodes[3].txn) == 7);
}

static void test_quorum_majority_four(void) {
    size = 4;
    master = 1;
    block_view_to = 4;
    for (uint8_t id = 1; id <= size; ++id) {
        address_node(id, 1);
        assert(will_txn_set_policy(nodes[id].txn, WILL_MEMBER_QUORUM));
    }
    advance(1100);
    for (uint8_t id = 1; id < 4; ++id)
        assert(will_txn_participants(nodes[id].txn) == 7);
    assert(!will_txn_ready(nodes[4].txn));
    assert(will_txn_begin(nodes[1].txn, 3, 2, 0, 250) == WILL_WCP_OK);
    advance(300);
    assert(will_txn_state(nodes[1].txn) == WILL_TXN_COMMITTED);
    block_view_to = 0;
    advance(1200);
    check_cluster(2, 1);
}
