static void test_fetch_batch(void) {
    master = 2;
    size = 3;
    wide = true;
    for (uint8_t i = 1; i <= size; ++i)
        managed_node(i, 1);
    advance(900);
    will_mem_ref_t ref;
    address_result_t allocated = {0};
    uint8_t source[4] = {1, 2, 3, 4};
    assert(will_mem_alloc(nodes[1].memory, sizeof source, &ref, 800,
                          managed_done, &allocated) == WILL_OK);
    advance(300);
    assert(allocated.calls == 1 && allocated.status == WILL_OK);
    assert(will_mem_write(nodes[1].memory, ref, 0, source, sizeof source) == WILL_OK);
    /* fetchv concatenates in caller order, even when ranges overlap. */
    will_range_t ranges[] = {{2, 2}, {0, 2}, {1, 2}};
    const uint8_t expected[] = {3, 4, 1, 2, 2, 3};
    uint8_t packed[sizeof expected];
    address_result_t vector_result = {0};
    memset(packed, 0x99, sizeof packed);
    assert(will_mem_fetchv(nodes[1].memory, ref, ranges, 3, packed, sizeof packed,
                           200, memory_done, &vector_result) == WILL_OK);
    assert(vector_result.calls == 1 && vector_result.status == WILL_OK);
    assert(memcmp(packed, expected, sizeof packed) == 0);

    vector_result = (address_result_t){0};
    memset(packed, 0x99, sizeof packed);
    assert(will_mem_fetchv(nodes[3].memory, ref, ranges, 3, packed, sizeof packed,
                           200, memory_done, &vector_result) == WILL_OK);
    assert(vector_result.calls == 0);
    memset(ranges, 0, sizeof ranges); /* Caller may reuse descriptors immediately. */
    advance(100);
    assert(vector_result.calls == 1 && vector_result.status == WILL_OK);
    assert(memcmp(packed, expected, sizeof packed) == 0);
    advance(100);
    assert(vector_result.calls == 1);
    uint8_t owner_bytes[sizeof source];
    assert(will_mem_read(nodes[1].memory, ref, 0, owner_bytes, sizeof owner_bytes) == WILL_OK);
    assert(memcmp(owner_bytes, source, sizeof source) == 0);
    assert(will_mem_read(nodes[3].memory, ref, 0, owner_bytes, sizeof owner_bytes) == WILL_ERR_REJECTED);

    will_range_t invalid[] = {{3, 2}};
    vector_result = (address_result_t){0};
    memset(packed, 0x99, sizeof packed);
    assert(will_mem_fetchv(nodes[3].memory, ref, invalid, 1, packed, sizeof packed,
                           200, memory_done, &vector_result) == WILL_ERR_INVALID);
    assert(vector_result.calls == 0);
    for (unsigned i = 0; i < sizeof packed; ++i) assert(packed[i] == 0x99);
    will_range_t timeout_range[] = {{0, 2}, {2, 2}};
    assert(will_mem_fetchv(nodes[3].memory, ref, timeout_range, 2, packed, sizeof packed,
                           3, memory_done, &vector_result) == WILL_OK);
    advance(4);
    assert(vector_result.calls == 1 && vector_result.status == WILL_ERR_TIMEOUT);
    advance(100);
    assert(vector_result.calls == 1);
    for (unsigned i = 0; i < sizeof packed; ++i) assert(packed[i] == 0x99);

    will_wcp_stats_t before, after;
    will_wcp_stats(nodes[3].wcp, &before);
    uint8_t out[4] = {0};
    address_result_t reports[4] = {0};
    for (unsigned i = 0; i < 3; ++i)
        assert(will_mem_fetch(nodes[3].memory, ref, i, out + i, 1, 200,
                              memory_done, reports + i) == WILL_OK);
    advance(2);
    will_wcp_stats(nodes[3].wcp, &after);
    unsigned request_frames = after.tx_frames - before.tx_frames;
    advance(100);
    for (unsigned i = 0; i < 3; ++i)
        assert(reports[i].calls == 1 && reports[i].status == WILL_OK && out[i] == source[i]);
    printf("fetch_batch: same-peer request frames=%u, successful reads=3\n", request_frames);
    assert(request_frames == 1);

    memset(reports, 0, sizeof reports);
    memset(out, 0x99, sizeof out);
    /* First entry expires while siblings remain live. Reuse its local slot
     * before the former batch can settle to verify callback ID fencing. */
    assert(will_mem_fetch(nodes[3].memory, ref, 0, out, 1, 3,
                          memory_done, reports) == WILL_OK);
    for (unsigned i = 1; i < 3; ++i)
        assert(will_mem_fetch(nodes[3].memory, ref, i, out + i, 1, 200,
                              memory_done, reports + i) == WILL_OK);
    advance(4);
    assert(reports[0].calls == 1 && reports[0].status == WILL_ERR_TIMEOUT && out[0] == 0x99);
    assert(will_mem_fetch(nodes[3].memory, ref, 3, out + 3, 1, 200,
                          memory_done, reports + 3) == WILL_OK);
    advance(200);
    assert(reports[0].calls == 1 && out[0] == 0x99);
    for (unsigned i = 1; i < 4; ++i)
        assert(reports[i].calls == 1 && reports[i].status == WILL_OK && out[i] == source[i]);
}
