static void fill_control_queue(will_wcp_t *net, uint8_t peer, uint32_t tickets[8]) {
    const will_wcp_options_t opt = {.priority = WILL_WCP_P0, .reliable = true};
    for (unsigned i = 0; i < 8; ++i)
        assert(will_wcp_send(net, peer, WILL_WCP_ECHO, sample, 1, &opt,
                             NULL, NULL, &tickets[i]) == WILL_WCP_OK);
    assert(will_wcp_send(net, peer, WILL_WCP_ECHO, sample, 1, &opt,
                         NULL, NULL, NULL) == WILL_WCP_BUSY);
}

static void test_txn_fanout(void) {
    size = 8;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id)
        cluster_node(id, 1);
    advance(750);
    check_cluster(0, 0);
    will_txn_t *leader = nodes[master].txn;
    uint32_t tickets[8];
    fill_control_queue(nodes[master].wcp, 1, tickets);
    assert(will_txn_begin(leader, 3, 1, 0, 600) == WILL_WCP_OK);
    assert(will_txn_begin(leader, 4, 3, 0, 600) == WILL_WCP_OK);
    assert(will_txn_begin(leader, 5, 4, 0, 600) == WILL_WCP_OK);
    assert(will_txn_page_state(leader, 3) == WILL_TXN_PREPARING);
    assert(will_txn_begin(leader, 3, 3, 0, 600) == WILL_WCP_BUSY);
    advance(500);
    check_cluster(1, 1);
    for (uint8_t id = 1; id <= size; ++id) {
        will_resource_t entry;
        assert(will_txn_get(nodes[id].txn, 4, &entry) && entry.owner == 3);
        assert(will_txn_get(nodes[id].txn, 5, &entry) && entry.owner == 4);
    }
    // Decisions queued under P0 pressure still own their transaction slots.
    fill_control_queue(nodes[master].wcp, 1, tickets);
    assert(will_txn_begin(leader, 3, 0, 1, 600) == WILL_WCP_OK);
    assert(will_txn_abort(leader));
    assert(!will_txn_ready(leader));
    assert(will_txn_begin(leader, 3, 0, 1, 600) == WILL_WCP_BUSY);
    advance(180);
    check_cluster(1, 1);
    assert(will_txn_begin(leader, 3, 0, 1, 600) == WILL_WCP_OK);
    advance(250);
    check_cluster(0, 2);

    // A follower can stage the page while its own control queue is full.
    // Preserve its vote until congestion clears instead of rejecting PREPARE.
    drop_forever = WILL_WCP_ECHO;
    fill_control_queue(nodes[1].wcp, master, tickets);
    assert(will_txn_begin(leader, 3, 1, 2, 600) == WILL_WCP_OK);
    advance(30);
    assert(will_txn_page_state(nodes[1].txn, 3) == WILL_TXN_PREPARING);
    assert(will_txn_page_state(leader, 3) == WILL_TXN_PREPARING);
    for (unsigned i = 0; i < 8; ++i)
        will_wcp_cancel(nodes[1].wcp, tickets[i]);
    drop_forever = 0;
    advance(200);
    check_cluster(1, 3);
}
