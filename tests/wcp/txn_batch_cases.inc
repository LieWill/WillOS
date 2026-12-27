static void txn_batch_assert_page(uint8_t page, uint8_t owner, uint32_t generation) {
    for (uint8_t id = 1; id <= size; ++id) {
        will_resource_t entry;
        assert(will_txn_get(nodes[id].txn, page, &entry));
        assert(entry.owner == owner && entry.generation == generation);
    }
}

static uint64_t txn_batch_frames(void) {
    uint64_t frames = 0;
    for (uint8_t id = 1; id <= size; ++id) {
        will_wcp_stats_t stats;
        will_wcp_stats(nodes[id].wcp, &stats);
        frames += stats.tx_frames;
    }
    return frames;
}

static void test_txn_batch(void) {
    size = 8;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id)
        cluster_node(id, 1);
    advance(750);
    check_cluster(0, 0);
    uint64_t start = now, frames = txn_batch_frames();
    unsigned messages = traffic;
    will_txn_t *leader = nodes[master].txn;
    for (uint8_t page = 3; page < 6; ++page)
        assert(will_txn_begin(leader, page, page, 0, 600) == WILL_WCP_OK);
    while (!will_txn_ready(leader) && now - start < 500)
        advance(1);
    assert(will_txn_ready(leader));
    for (uint8_t page = 3; page < 6; ++page)
        txn_batch_assert_page(page, page, 1);
    printf("txn_batch nodes=%u tx_frames=%llu control_frames=%u elapsed_ms=%llu\n",
           size, (unsigned long long)(txn_batch_frames() - frames),
           traffic - messages, (unsigned long long)(now - start));
    // Baseline a4610a1: 111 frames. This generous bound accommodates incidental
    // heartbeat frames, while requiring meaningful air-time reduction.
    assert(txn_batch_frames() - frames < 80);
}

static bool txn_batch_reject_prepare(void *ctx, uint32_t seq, uint8_t page,
                                    will_resource_t old, will_resource_t next) {
    (void)seq; (void)old; (void)next;
    return *(uint8_t *)ctx != 1 || page != 4;
}
static will_wcp_status_t txn_batch_progress(void *ctx, uint32_t seq, uint8_t page) {
    (void)ctx; (void)seq; (void)page;
    return WILL_WCP_OK;
}
static void txn_batch_finish(void *ctx, uint32_t seq, uint8_t page, will_resource_t entry) {
    (void)ctx; (void)seq; (void)page; (void)entry;
}

static void test_txn_batch_fault(void) {
    size = 8;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id)
        cluster_node(id, 1);
    advance(750);
    check_cluster(0, 0);
    will_txn_t *leader = nodes[master].txn;
    // Drop a full prepare batch to one live peer; no transaction may commit.
    drop_forever = WILL_WCP_PREPARE_BATCH;
    for (uint8_t page = 3; page < 6; ++page)
        assert(will_txn_begin(leader, page, page, 0, 100) == WILL_WCP_OK);
    advance(300);
    for (uint8_t page = 3; page < 6; ++page)
        txn_batch_assert_page(page, 0, 0);
    drop_forever = 0;
    // Independent semantic rejection in one entry plus duplicate container.
    for (uint8_t id = 1; id <= size; ++id) {
        const will_txn_participant_t hooks = {
            .ctx = &nodes[id].id, .prepare = txn_batch_reject_prepare,
            .progress = txn_batch_progress, .finish = txn_batch_finish
        };
        assert(will_txn_participant(nodes[id].txn, &hooks));
    }
    duplicate_type = WILL_WCP_PREPARE_BATCH;
    for (uint8_t page = 3; page < 6; ++page)
        assert(will_txn_change(leader, page, page, 0, 0, 128, 500) == WILL_WCP_OK);
    advance(800);
    txn_batch_assert_page(4, 0, 0);
    for (uint8_t page = 3; page < 6; page += 2) {
        will_resource_t entry;
        assert(will_txn_get(leader, page, &entry));
        assert((entry.owner == page && entry.generation == 1) ||
               (entry.owner == 0 && entry.generation == 0));
        txn_batch_assert_page(page, entry.owner, entry.generation);
    }
    assert(will_txn_ready(leader));
    duplicate_type = 0;

    // Losing a complete grouped VOTE must not authorize any page.
    drop_forever = WILL_WCP_VOTE_BATCH;
    for (uint8_t page = 6; page < 9; ++page)
        assert(will_txn_begin(leader, page, 1, 0, 100) == WILL_WCP_OK);
    advance(350);
    for (uint8_t page = 6; page < 9; ++page)
        txn_batch_assert_page(page, 0, 0);
    drop_forever = 0;

    // The decision is already durable when a grouped notification is lost.
    // Keep all recipient obligations alive through retry, then resynchronize.
    drop_forever = WILL_WCP_DECISION_BATCH;
    for (uint8_t page = 6; page < 9; ++page)
        assert(will_txn_begin(leader, page, 1, 0, 500) == WILL_WCP_OK);
    advance(100);
    assert(!will_txn_ready(leader));
    for (uint8_t page = 6; page < 9; ++page) {
        will_resource_t e;
        assert(will_txn_get(leader, page, &e) && e.owner == 1 && e.generation == 1);
        assert(will_txn_page_state(nodes[1].txn, page) == WILL_TXN_PREPARING);
    }
    assert(!will_txn_set_leader(leader, (will_leader_t){2, master}));
    advance(2100);
    assert(will_txn_ready(leader));
    for (uint8_t page = 6; page < 9; ++page)
        txn_batch_assert_page(page, 1, 1);
    drop_forever = 0;
}
