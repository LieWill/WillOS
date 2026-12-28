/* Use the existing single-channel transport, not a new packet scheduler. */
static void test_network_guard(bool guarded) {
    serial_model = true;
    wide = true;
    size = 2;
    will_runtime_config_t config = {.master = 1, .roster = 3, .page_size = 4096};
    for (unsigned i = 1; i <= size; ++i) {
        config.network = node_config(i, 1, false);
        if (guarded && i == 1) config.network.control_guard_ms = 2;
        nodes[i].runtime = will_runtime_open(&config);
        assert(nodes[i].runtime);
        nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
        assert(will_wcp_register(nodes[i].wcp, WILL_WCP_ECHO, receive_sample, &nodes[i]));
    }
    for (size_t i = 0; i < sizeof(sample); ++i) sample[i] = i * 17u;
    advance(700);
    will_runtime_background_t pressure;
    assert(!will_runtime_background_sample(NULL, &pressure));
    assert(pressure.reasons == WILL_BACKGROUND_INACTIVE);
    for (unsigned i = 1; i <= size; ++i)
        assert(will_runtime_state(nodes[i].runtime) == WILL_RUNTIME_ACTIVE);
    /* Let startup control queues drain before the background idle check. */
    for (unsigned i=0; i<40 && !will_runtime_background_sample(nodes[1].runtime,&pressure); ++i)
        advance(1);
    assert(will_runtime_background_sample(nodes[1].runtime, &pressure));
    assert(!pressure.heap_known && pressure.link.large_free == 4 &&
           pressure.link.rx_free == 2);
    will_wcp_stats_t before, after;
    will_wcp_stats(nodes[1].wcp, &before);
    blocked = 1;
    completion_t reports[15] = {0};
    for (unsigned i=0; i<15; ++i) {
        will_wcp_priority_t lane = i < 6 ? WILL_WCP_P1 :
                                    i < 9 ? WILL_WCP_P2 : WILL_WCP_P0;
        size_t length = lane == WILL_WCP_P2 ? 4096 : 32;
        will_wcp_options_t opts = {.priority = lane, .reliable=true};
        assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample,
                             length, &opts, done, &reports[i], NULL) == WILL_WCP_OK);
    }
    advance(16);
    assert(!will_runtime_background_sample(nodes[1].runtime, &pressure));
    assert(pressure.reasons & WILL_BACKGROUND_CONTROL);
    assert(pressure.reasons & WILL_BACKGROUND_TX);
    assert(pressure.link.oldest_p0_ms >= 12 && pressure.link.large_free == 1);
    blocked = 0;
    advance(750);
    for (unsigned i=0; i<15; ++i)
        assert(reports[i].calls==1 && reports[i].status==WILL_WCP_OK);
    assert(nodes[2].received == 15);
    will_wcp_stats(nodes[1].wcp, &after);
    assert(guarded ? after.control_boosts > before.control_boosts :
                     after.control_boosts == before.control_boosts);
    /* Every lane progresses, including P2, after the throttle is released. */
    for (unsigned i=0; i<40 && !will_runtime_background_sample(nodes[1].runtime,&pressure); ++i)
        advance(1);
    assert(will_runtime_background_sample(nodes[1].runtime,&pressure));
    assert(pressure.link.large_free==4 && pressure.link.lane_depth[0]==0 &&
        pressure.link.lane_depth[1]==0 && pressure.link.lane_depth[2]==0);
    will_runtime_owner_stats_t owner;
    will_runtime_owner_stats(nodes[1].runtime,&owner);
    assert(owner.calls && owner.max_gap_ms);
    printf("guard,%s,p0_wait=%llu,p1_wait=%llu,p2_wait=%llu,boosts=%llu,frames=%llu\n",
        guarded ? "on":"off",
        (unsigned long long)(after.queue_wait_ms[0]-before.queue_wait_ms[0]),
        (unsigned long long)(after.queue_wait_ms[1]-before.queue_wait_ms[1]),
        (unsigned long long)(after.queue_wait_ms[2]-before.queue_wait_ms[2]),
        (unsigned long long)(after.control_boosts-before.control_boosts),
        (unsigned long long)(after.tx_frames-before.tx_frames));
    for (unsigned i=1; i<=size; ++i) {
        assert(will_runtime_close(nodes[i].runtime)==WILL_OK);
        nodes[i].runtime=NULL;
        nodes[i].wcp=NULL;
    }
}
