typedef struct {
    unsigned calls;
    will_status_t status;
    will_page_id_t page;
} wdsm_result_t;

static void wdsm_done(will_status_t status, will_page_id_t page, void *ctx) {
    wdsm_result_t *result = ctx;
    ++result->calls;
    result->status = status;
    result->page = page;
}

static void test_wdsm_parallel(void) {
    master = 2;
    size = 3;
    wide = true;
    managed_page = 65536;
    for (unsigned id = 1; id <= size; ++id)
        managed_node(id, 1);
    advance(900);

    node_t *source = &nodes[1], *target = &nodes[3];
    assert(will_mem_enable_window(source->memory));
    will_mem_ref_t refs[3];
    uint8_t expected[3][4096], received[4096];
    for (unsigned i = 0; i < 3; ++i) {
        wdsm_result_t alloc = {0};
        memset(expected[i], 0x21 + i, sizeof(expected[i]));
        assert(will_mem_alloc(source->memory, sizeof(expected[i]), &refs[i], 1200,
                              wdsm_done, &alloc) == WILL_OK);
        advance(200);
        assert(alloc.calls == 1 && alloc.status == WILL_OK && alloc.page == i);
        assert(will_mem_write(source->memory, refs[i], 0, expected[i],
                              sizeof(expected[i])) == WILL_OK);
    }

    will_wdsm_trace_enable(source->memory, true);
    will_wdsm_trace_enable(target->memory, true);
    wdsm_result_t move[2] = {0};
    address_result_t fetch[2] = {0};
    drop_forever = WILL_WCP_MOVE_READY;
    assert(will_mem_acquire(target->memory, refs[0], 1800, wdsm_done, &move[0]) == WILL_OK);
    assert(will_mem_acquire(target->memory, refs[1], 1800, wdsm_done, &move[1]) == WILL_OK);
    advance(180);
    will_txn_t *leader = nodes[master].txn;
    assert(will_txn_page_state(leader, 0) == WILL_TXN_PREPARING);
    assert(will_txn_page_state(leader, 1) == WILL_TXN_PREPARING);
    will_resource_t old;
    uint8_t next_owner;
    for (uint8_t page = 0; page < 2; ++page) {
        assert(!move[page].calls);
        assert(will_txn_pending(leader, page, &old, &next_owner));
        assert(old.owner == 1 && next_owner == 3);
        assert(will_mem_write(source->memory, refs[page], 0, expected[page], 1) == WILL_ERR_BUSY);
    }
    assert(will_wdsm_deadline_ms(source->memory) > now + 1);
    assert(will_txn_request(leader, 0, 2, 1, 1, 4096, 100, 0, 0) == WILL_WCP_BUSY);
    will_wdsm_stats_t stats;
    will_wdsm_stats(source->memory, &stats);
    assert(stats.migration_batches == 2 && stats.migration_bytes == 2 * sizeof(expected[0]));

    uint8_t read[2] = {0};
    for (uint8_t i = 0; i < 2; ++i)
        assert(will_mem_fetch(target->memory, refs[2], i, &read[i], 1, 500,
                              memory_done, &fetch[i]) == WILL_OK);
    advance(120);
    for (unsigned i = 0; i < 2; ++i)
        assert(fetch[i].calls == 1 && fetch[i].status == WILL_OK && read[i] == expected[2][i]);

    drop_forever = 0;
    bool saw_scrub = false;
    for (unsigned elapsed = 0; elapsed < 700; ++elapsed) {
        advance(1);
        will_wdsm_stats(source->memory, &stats);
        saw_scrub |= stats.scrub_queue_depth != 0;
    }
    assert(saw_scrub);
    for (unsigned i = 0; i < 2; ++i) {
        assert(move[i].calls == 1 && move[i].status == WILL_OK);
        assert(will_mem_read(target->memory, refs[i], 0, received, sizeof(received)) == WILL_OK);
        assert(!memcmp(received, expected[i], sizeof(received)));
    }
    will_wdsm_trace_t src_trace[2], dst_trace[2];
    assert(will_wdsm_trace_read(source->memory, src_trace, 2) == 2);
    assert(will_wdsm_trace_read(target->memory, dst_trace, 2) == 2);
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned source_events = (1u << WILL_WDSM_TRACE_PREPARE) |
            (1u << WILL_WDSM_TRACE_AUTH) | (1u << WILL_WDSM_TRACE_DATA) |
            (1u << WILL_WDSM_TRACE_FINISH);
        const unsigned target_events = (1u << WILL_WDSM_TRACE_PREPARE) |
            (1u << WILL_WDSM_TRACE_DATA) | (1u << WILL_WDSM_TRACE_READY) |
            (1u << WILL_WDSM_TRACE_FINISH);
        unsigned j = dst_trace[0].page == src_trace[i].page ? 0 : 1;
        assert(src_trace[i].sequence == dst_trace[j].sequence);
        assert(src_trace[i].page == dst_trace[j].page);
        assert((src_trace[i].valid & source_events) == source_events);
        assert((dst_trace[j].valid & target_events) == target_events);
        assert(src_trace[i].at_ms[WILL_WDSM_TRACE_PREPARE] <= src_trace[i].at_ms[WILL_WDSM_TRACE_DATA]);
        assert(dst_trace[j].at_ms[WILL_WDSM_TRACE_DATA] <= dst_trace[j].at_ms[WILL_WDSM_TRACE_FINISH]);
    }
    will_wdsm_stats(source->memory, &stats);
    assert(stats.migration_count == 2 && stats.max_migration_ms > 0);
    assert(stats.scrubbed_bytes == 2 * managed_page);
    assert(stats.scrub_queue_depth == 0 && stats.poisoned_pages == 0);
}
