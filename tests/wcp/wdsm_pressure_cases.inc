/* Eight nodes, three independent ownership changes, and a hot stable page
 * fetched by all seven remote nodes. The same deterministic simulated bus
 * can be used before/after changes; its virtual time is not radio throughput. */
static void test_wdsm_pressure_mode(bool runtime_mode) {
    master = 2;
    size = 8;
    wide = true;
    managed_page = 4096;
    will_wdsm_memory_t *memory[9] = {0};
    will_gaddr_space_t *address[9] = {0};
    will_txn_t *directory[9] = {0};
    for (uint8_t i = 1; i <= size; ++i) {
        if (runtime_mode) {
            will_runtime_config_t config = {
                .master = master, .roster = 0xff, .base = 0x10000000,
                .page_size = managed_page, .network = node_config(i, 1, false),
            };
            nodes[i].runtime = will_runtime_open(&config);
            assert(nodes[i].runtime);
            nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
            memory[i] = will_runtime_memory(nodes[i].runtime);
            address[i] = will_runtime_addresses(nodes[i].runtime);
            directory[i] = will_runtime_txn(nodes[i].runtime);
        } else {
            managed_node(i, 1);
            memory[i] = nodes[i].memory;
            address[i] = nodes[i].addresses;
            directory[i] = nodes[i].txn;
        }
    }
    advance(1500);
    if (runtime_mode)
        for (uint8_t i = 1; i <= size; ++i)
            assert(will_runtime_state(nodes[i].runtime) == WILL_RUNTIME_ACTIVE);

    static uint8_t expected[4][4096], out[7][3][4096];
    will_mem_ref_t refs[4];
    for (unsigned i = 0; i < 4; ++i) {
        wdsm_result_t alloc = {0};
        memset(expected[i], 0x41 + i, sizeof(expected[i]));
        assert(will_mem_alloc(memory[1], sizeof(expected[i]), &refs[i],
                              1000, wdsm_done, &alloc) == WILL_OK);
        advance(300);
        assert(alloc.calls == 1 && alloc.status == WILL_OK && alloc.page == i);
        assert(will_mem_write(memory[1], refs[i], 0, expected[i],
                              sizeof(expected[i])) == WILL_OK);
    }

    wdsm_result_t moves[3] = {0};
    address_result_t reads[7][3] = {0};
    unsigned accepted_write = 0, accepted_read = 0;
    uint64_t start = now;
    for (unsigned i = 0; i < 3; ++i)
        if (will_mem_acquire(memory[i + 3], refs[i], 2500,
                             wdsm_done, &moves[i]) == WILL_OK)
            ++accepted_write;
    for (unsigned peer = 2; peer <= size; ++peer)
        for (unsigned j = 0; j < 3; ++j)
            if (will_mem_fetch(memory[peer], refs[3], 0,
                               out[peer - 2][j], sizeof(expected[3]), 2500,
                               memory_done, &reads[peer - 2][j]) == WILL_OK)
                ++accepted_read;
    unsigned peak = 0;
    uint64_t move_ms = 0, fetch_ms = 0;
    for (unsigned i = 0; i < 2700; ++i) {
        advance(1);
        unsigned preparing = 0, move_calls = 0, read_calls = 0;
        for (unsigned j = 0; j < 3; ++j) {
            preparing += will_txn_page_state(directory[master], j) == WILL_TXN_PREPARING;
            move_calls += moves[j].calls;
        }
        for (unsigned p = 0; p < 7; ++p)
            for (unsigned j = 0; j < 3; ++j)
                read_calls += reads[p][j].calls;
        if (preparing > peak)
            peak = preparing;
        if (move_calls == accepted_write && !move_ms)
            move_ms = now - start;
        if (read_calls == accepted_read && !fetch_ms)
            fetch_ms = now - start;
        if (move_ms && fetch_ms)
            break;
    }
    unsigned success_write = 0, success_read = 0;
    for (unsigned i = 0; i < 3; ++i)
        if (moves[i].calls == 1 && moves[i].status == WILL_OK) {
            uint8_t actual[4096];
            assert(will_mem_read(memory[i + 3], refs[i], 0, actual,
                                 sizeof(actual)) == WILL_OK);
            assert(!memcmp(expected[i], actual, sizeof(actual)));
            ++success_write;
        }
    for (unsigned p = 0; p < 7; ++p)
        for (unsigned j = 0; j < 3; ++j)
            if (reads[p][j].calls == 1 && reads[p][j].status == WILL_OK) {
                assert(!memcmp(expected[3], out[p][j], sizeof(expected[3])));
                ++success_read;
            } else {
                assert(out[p][j][0] == 0);
            }
    printf("wdsm_pressure%s: move=%u/%u fetch=%u/%u peak_preparing=%u "
           "move_complete_ms=%llu fetch_complete_ms=%llu bytes_verified=%zu\n",
           runtime_mode ? "_runtime" : "",
           success_write, accepted_write, success_read, accepted_read, peak,
           (unsigned long long)move_ms, (unsigned long long)fetch_ms,
           (success_write + success_read) * sizeof(expected[0]));
    assert(accepted_write == 3 && success_write == 3);
    assert(accepted_read == 21 && success_read == 21);
    assert(peak == 3);
    advance(500);
    for (unsigned id = 1; id <= size; ++id)
        for (unsigned i = 0; i < 3; ++i) {
            will_page_entry_t e;
            assert(will_gaddr_query(address[id], i, &e) == WILL_OK);
            assert(e.owner == i + 3 && e.generation == refs[i].generation &&
                   e.ownership == 2);
        }
    if (runtime_mode)
        for (uint8_t i = 1; i <= size; ++i) {
            assert(will_runtime_close(nodes[i].runtime) == WILL_OK);
            nodes[i].runtime = NULL;
            nodes[i].wcp = NULL;
        }
}

static void test_wdsm_pressure(void) {
    test_wdsm_pressure_mode(false);
}

static void test_wdsm_runtime_pressure(void) {
    test_wdsm_pressure_mode(true);
}
