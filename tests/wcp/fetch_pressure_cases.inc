static void test_fetch_pressure(void) {
    master = 2;
    size = 8;
    wide = true;
    managed_page = 65536;
    for (uint8_t i = 1; i <= size; ++i)
        managed_node(i, 1);
    advance(1500);
    static uint8_t data[4096], out[7][3][4096];
    memset(data, 0x57, sizeof(data));
    will_mem_ref_t ref;
    address_result_t allocated = {0};
    assert(will_mem_alloc(nodes[1].memory, sizeof(data), &ref, 1000,
                          managed_done, &allocated) == WILL_OK);
    advance(500);
    assert(allocated.calls == 1 && allocated.status == WILL_OK);
    assert(will_mem_write(nodes[1].memory, ref, 0, data, sizeof(data)) == WILL_OK);
    address_result_t reports[7][3] = {0};
    unsigned accepted = 0, success = 0, errors = 0;
    uint64_t start = now;
    for (uint8_t i = 2; i <= size; ++i)
        for (unsigned j = 0; j < 3; ++j) {
            unsigned p = i - 2;
            if (will_mem_fetch(nodes[i].memory, ref, 0, out[p][j], sizeof(data),
                               2000, memory_done, &reports[p][j]) == WILL_OK)
                ++accepted;
        }
    uint64_t completed = 0;
    while (now - start < 2200) {
        advance(1);
        unsigned calls = 0;
        for (unsigned p = 0; p < 7; ++p)
            for (unsigned j = 0; j < 3; ++j)
                calls += reports[p][j].calls;
        if (calls == accepted && !completed)
            completed = now - start;
    }
    for (unsigned p = 0; p < 7; ++p)
        for (unsigned j = 0; j < 3; ++j)
            if (reports[p][j].calls == 1) {
                if (reports[p][j].status == WILL_OK) {
                    ++success;
                    assert(!memcmp(data, out[p][j], sizeof(data)));
                } else {
                    ++errors;
                    assert(out[p][j][0] == 0);
                }
            }
    printf("fetch_pressure: accepted=%u success=%u errors=%u complete_ms=%llu bytes=%zu\n",
           accepted, success, errors, (unsigned long long)completed, success * sizeof(data));
    assert(accepted == 21 && success == 21 && !errors);
}

static void test_fetch_backpressure(void) {
    master = 2;
    size = 8;
    wide = true;
    managed_page = 65536;
    for (uint8_t i = 1; i <= size; ++i)
        managed_node(i, 1);
    advance(1500);
    static uint8_t data[4096], out[7][3][4096], moving[32768], copied[32768];
    memset(data, 0x57, sizeof(data));
    memset(moving, 0x91, sizeof(moving));
    will_mem_ref_t ref, move_ref, no_ref;
    wdsm_result_t alloc[3] = {0}, migrated = {0};
    assert(will_mem_alloc(nodes[1].memory, sizeof(data), &ref, 1000,
                          wdsm_done, &alloc[0]) == WILL_OK);
    assert(will_mem_alloc(nodes[1].memory, sizeof(moving), &move_ref, 1000,
                          wdsm_done, &alloc[1]) == WILL_OK);
    assert(ref.address != move_ref.address);
    assert(will_mem_alloc(nodes[1].memory, sizeof(data), &no_ref, 1000,
                          wdsm_done, &alloc[2]) == WILL_ERR_BUSY);
    advance(500);
    assert(alloc[0].calls == 1 && alloc[0].status == WILL_OK);
    assert(alloc[1].calls == 1 && alloc[1].status == WILL_OK);
    assert(!alloc[2].calls);
    assert(will_mem_write(nodes[1].memory, ref, 0, data, sizeof(data)) == WILL_OK);
    assert(will_mem_write(nodes[1].memory, move_ref, 0, moving, sizeof(moving)) == WILL_OK);

    /* Eight held P0 reservations occupy every outbound control slot at node 3.
     * An accepted fetch must wait for one to free, not fail immediately. */
    will_wcp_reservation_t held[8];
    const will_wcp_options_t options = {.priority = WILL_WCP_P0, .reliable = true};
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t *payload;
        assert(will_wcp_tx_reserve(nodes[3].wcp, 1, WILL_WCP_ECHO, 1,
                                   &options, 0, &held[i], &payload) == WILL_WCP_OK);
    }
    address_result_t queued[2] = {0};
    uint8_t byte[2] = {0xa1, 0xa2};
    assert(will_mem_fetch(nodes[3].memory, ref, 0, &byte[0], 1, 10,
                          memory_done, &queued[0]) == WILL_OK);
    assert(will_mem_fetch(nodes[3].memory, ref, 0, &byte[1], 1, 200,
                          memory_done, &queued[1]) == WILL_OK);
    advance(30);
    assert(queued[0].calls == 1 && queued[0].status == WILL_ERR_TIMEOUT && byte[0] == 0xa1);
    assert(!queued[1].calls);
    for (unsigned i = 0; i < 8; ++i)
        will_wcp_tx_release(held[i]);
    advance(100);
    assert(queued[1].calls == 1 && queued[1].status == WILL_OK && byte[1] == 0x57);

    assert(will_mem_acquire(nodes[3].memory, move_ref, 3000,
                            wdsm_done, &migrated) == WILL_OK);
    address_result_t reports[7][3] = {0};
    for (uint8_t i = 2; i <= size; ++i)
        for (unsigned j = 0; j < 3; ++j) {
            unsigned p = i - 2;
            assert(will_mem_fetch(nodes[i].memory, ref, 0, out[p][j], sizeof(data),
                                    3000, memory_done, &reports[p][j]) == WILL_OK);
        }
    advance(3300);
    assert(migrated.calls == 1 && migrated.status == WILL_OK);
    assert(will_mem_read(nodes[3].memory, move_ref, 0, copied, sizeof(copied)) == WILL_OK);
    assert(!memcmp(moving, copied, sizeof(moving)));
    for (unsigned p = 0; p < 7; ++p)
        for (unsigned j = 0; j < 3; ++j) {
            assert(reports[p][j].calls == 1 && reports[p][j].status == WILL_OK);
            assert(!memcmp(data, out[p][j], sizeof(data)));
        }
}
