/* Same shared-channel model as serial_channel_cases.inc. The flags change
 * local scheduling only; there are no additional wire fields. */
static void time_sync_start(unsigned id, uint64_t epoch, will_time_sync_policy_t policy,
                            bool consumer, bool timeslots) {
    will_wcp_config_t c = node_config(id, epoch, false);
    c.time_sync_policy = policy;
    c.clock_consumer = consumer;
    c.timeslots = timeslots;
    nodes[id].wcp = will_wcp_create(&c);
    assert(nodes[id].wcp && will_wcp_start(nodes[id].wcp) == WILL_WCP_OK);
    assert(will_wcp_register(nodes[id].wcp, WILL_WCP_ECHO, receive_sample, &nodes[id]));
}

static will_wcp_node_status_t time_sync_peer(unsigned node, unsigned peer) {
    will_wcp_node_status_t state;
    assert(will_wcp_node_status(nodes[node].wcp, peer, &state));
    return state;
}

static void time_sync_require_peers(uint64_t epoch8) {
    for (unsigned n = 1; n <= size; ++n)
        for (unsigned p = 1; p <= size; ++p)
            if (p != n) {
                const will_wcp_node_status_t status = time_sync_peer(n, p);
                assert(status.online && status.epoch == (p == 8 ? epoch8 : 1));
            }
}

static void test_time_sync_idle(bool consumer_only) {
    size = 8; master = 2; serial_model = wide = true;
    const will_time_sync_policy_t policy = consumer_only
        ? WILL_TIME_SYNC_CONSUMER_ONLY : WILL_TIME_SYNC_LEGACY;
    for (unsigned i = 1; i <= size; ++i)
        time_sync_start(i, 1, policy, false, false);
    advance(6000);
    time_sync_require_peers(1);
    uint64_t first = now;
    air_frames = air_busy = air_bytes = 0;
    memset(air_types, 0, sizeof air_types);
    memset(air_type_bytes, 0, sizeof air_type_bytes);
    advance(8000);
    time_sync_require_peers(1);
    unsigned clock_ok = 0;
    for (unsigned i = 1; i <= size; ++i)
        if (i != master)
            clock_ok += time_sync_peer(i, master).clock_valid;
    assert(consumer_only ? !clock_ok : clock_ok == size - 1);
    assert(consumer_only ? !air_types[WILL_WCP_TIME] : air_types[WILL_WCP_TIME] > 0);
    assert(air_types[WILL_WCP_HEARTBEAT]);
    printf("time_idle,%s,ms=%llu,frames=%llu,wire_bytes=%llu,heartbeat=%llu,time=%llu,clock_valid=%u\n",
        consumer_only ? "consumer_only" : "legacy",
        (unsigned long long)(now-first), (unsigned long long)air_frames,
        (unsigned long long)air_bytes, (unsigned long long)air_types[WILL_WCP_HEARTBEAT],
        (unsigned long long)air_types[WILL_WCP_TIME], clock_ok);
    uint64_t total = 0;
    for (unsigned type=1; type<WILL_WCP_TYPE_COUNT; ++type) {
        total += air_types[type];
        if (air_types[type])
            printf("time_idle_type,%u,%llu,%llu\n", type,
                (unsigned long long)air_types[type], (unsigned long long)air_type_bytes[type]);
    }
    assert(total == air_frames);

    isolated=8;
    bool saw_offline=false;
    for (unsigned i=0; i<3200; ++i) {
        const will_wcp_node_status_t old=time_sync_peer(1,8);
        advance(1);
        const will_wcp_node_status_t s=time_sync_peer(1,8);
        if (!s.online && old.online) {
            assert(clock_ms(&nodes[1]) >= old.seen_ms + 3000);
            assert(!s.clock_valid);
            printf("time_idle_offline,%s,age_ms=%llu\n",consumer_only?"consumer_only":"legacy",
                (unsigned long long)(clock_ms(&nodes[1])-old.seen_ms));
            saw_offline=true;
        }
    }
    assert(saw_offline);
    will_wcp_node_status_t status=time_sync_peer(1,8);
    assert(!status.online);
    isolated=0;
    advance(4500);
    time_sync_require_peers(1);
    /* A new boot identity must still be seen through JOIN/challenge. */
    will_wcp_destroy(nodes[8].wcp);
    nodes[8].wcp=NULL;
    time_sync_start(8,2,policy,false,false);
    advance(4500);
    time_sync_require_peers(2);
}

static void test_time_sync_clock(void) {
    /* Reference only replies; one explicit subscriber and one timeslot
     * subscriber are active under exactly the same CONSUMER_ONLY policy.
     * The fourth node has no consumer. */
    size=4; master=1; serial_model=wide=true;
    for (unsigned i=1; i<=size; ++i)
        time_sync_start(i,1,WILL_TIME_SYNC_CONSUMER_ONLY,i==2,i==3);
    advance(6000);
    time_sync_require_peers(1);
    assert(time_sync_peer(2,1).clock_valid);
    assert(time_sync_peer(3,1).clock_valid);
    assert(!time_sync_peer(4,1).clock_valid);
    will_wcp_node_status_t before=time_sync_peer(2,1);
    assert(before.offset_ms<0);
    assert(will_wcp_set_time_sync(nodes[2].wcp,WILL_TIME_SYNC_CONSUMER_ONLY,false));
    advance(4500);
    assert(time_sync_peer(2,1).online && !time_sync_peer(2,1).clock_valid);
    assert(time_sync_peer(3,1).clock_valid); /* timeslots cannot be opted out. */
    assert(will_wcp_set_time_sync(nodes[4].wcp,WILL_TIME_SYNC_LEGACY,false));
    advance(4500);
    assert(time_sync_peer(4,1).clock_valid); /* reference unchanged, legacy interop */
    drop_forever=WILL_WCP_TIME;
    advance(4500);
    assert(time_sync_peer(3,1).online && !time_sync_peer(3,1).clock_valid);
    assert(time_sync_peer(4,1).online && !time_sync_peer(4,1).clock_valid);
    drop_forever=0;
    advance(4500);
    assert(time_sync_peer(3,1).clock_valid && time_sync_peer(4,1).clock_valid);
    assert(!will_wcp_set_time_sync(nodes[2].wcp,(will_time_sync_policy_t)99,false));
    assert(will_wcp_set_time_sync(nodes[2].wcp,WILL_TIME_SYNC_CONSUMER_ONLY,true));
    advance(4500);
    assert(time_sync_peer(2,1).clock_valid);
}

static void test_time_sync_runtime(bool consumer_only) {
    serial_time_policy=consumer_only?WILL_TIME_SYNC_CONSUMER_ONLY:WILL_TIME_SYNC_LEGACY;
    test_serial_channel(consumer_only?"time_sync_runtime_consumer":"time_sync_runtime_legacy",true);
    assert(consumer_only ? !air_types[WILL_WCP_TIME] : air_types[WILL_WCP_TIME] > 0);
    uint64_t total=0;
    for (unsigned type=1;type<WILL_WCP_TYPE_COUNT;++type) total+=air_types[type];
    assert(total==air_frames);
}
