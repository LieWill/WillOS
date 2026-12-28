/* Host regressions for the 256-page allocator and WCP v7 copy grants. */
static void test_distributed_alloc(void) {
    master = 2;
    size = 4;
    for (unsigned id = 1; id <= size; ++id)
        managed_node(id, 1);
    advance(900);
    will_mem_ref_t refs[3];
    wdsm_result_t result[3] = {0};
    for (unsigned i = 0; i < 3; ++i)
        assert(will_mem_alloc(nodes[i + 1].memory, 4, &refs[i], 2000,
                              wdsm_done, &result[i]) == WILL_OK);
    advance(900);
    for (unsigned i = 0; i < 3; ++i) {
        assert(result[i].calls == 1 && result[i].status == WILL_OK);
        assert(result[i].page == 32 * i && refs[i].generation == 1);
        assert(refs[i].address == 0x10000000u + 4096u * result[i].page);
        for (unsigned n = 1; n <= size; ++n) {
            will_page_entry_t e;
            assert(will_gaddr_query(nodes[n].addresses, result[i].page, &e) == WILL_OK);
            assert(e.state == WILL_PAGE_ALLOCATED && e.owner == i + 1 &&
                   e.generation == 1 && e.ownership == 1 && e.bytes == 4);
        }
    }
}

/* Transport acceptance of the target PREPARE is not a staging vote.
 * A missing vote must suppress the source grant, including until timeout. */
static void test_direct_fence(void) {
    master = 2;
    size = 4;
    for (unsigned id = 1; id <= size; ++id)
        managed_node(id, 1);
    advance(900);
    will_mem_ref_t ref;
    wdsm_result_t alloc = {0}, move = {0};
    uint8_t value = 42;
    assert(will_mem_alloc(nodes[1].memory, 1, &ref, 1000, wdsm_done, &alloc) == WILL_OK);
    advance(300);
    assert(alloc.calls == 1 && alloc.status == WILL_OK);
    assert(will_mem_write(nodes[1].memory, ref, 0, &value, 1) == WILL_OK);
    trace_move = true;
    drop_src = 3;
    drop_forever = WILL_WCP_VOTE;
    assert(will_mem_acquire(nodes[3].memory, ref, 180, wdsm_done, &move) == WILL_OK);
    advance(50);
    assert(target_votes && !source_prepares && !batches && !move.calls);
    assert(will_mem_write(nodes[3].memory, ref, 0, &value, 1) == WILL_ERR_BUSY);
    assert(will_mem_write(nodes[1].memory, ref, 0, &value, 1) == WILL_OK);
    advance(600);
    assert(move.calls == 1 && move.status != WILL_OK && !source_prepares && !batches);
    check_object(ref, 1, 1, &value, 1);
}

/* Two pages share source 1. The source may get the grant for page 1
 * while page 0 is waiting for its new owner. A batch must not smuggle
 * the blocked page alongside the eligible one. */
static void test_direct_batch_gate(void) {
    master = 2;
    size = 4;
    for (unsigned id = 1; id <= size; ++id)
        managed_node(id, 1);
    advance(900);
    will_mem_ref_t refs[2];
    wdsm_result_t move[2] = {0};
    uint8_t values[2] = {17, 43}, out = 0;
    for (unsigned i = 0; i < 2; ++i) {
        wdsm_result_t alloc = {0};
        assert(will_mem_alloc(nodes[1].memory, 1, &refs[i], 1000, wdsm_done, &alloc) == WILL_OK);
        advance(200);
        assert(alloc.calls == 1 && alloc.status == WILL_OK && alloc.page == i);
        assert(will_mem_write(nodes[1].memory, refs[i], 0, &values[i], 1) == WILL_OK);
    }
    hold_third_vote = true;
    for (unsigned i = 0; i < 2; ++i)
        assert(will_mem_acquire(nodes[3+i].memory, refs[i], 1500, wdsm_done, &move[i]) == WILL_OK);
    advance(50);
    assert(will_txn_page_state(nodes[1].txn, 0) != WILL_TXN_PREPARING);
    assert(will_txn_page_state(nodes[1].txn, 1) == WILL_TXN_PREPARING);
    assert(!move[0].calls && !move[1].calls);
    ++values[0];
    assert(will_mem_write(nodes[1].memory, refs[0], 0, &values[0], 1) == WILL_OK);
    hold_third_vote = false;
    advance(600);
    for (unsigned i = 0; i < 2; ++i) {
        assert(move[i].calls == 1 && move[i].status == WILL_OK);
        assert(will_mem_read(nodes[3+i].memory, refs[i], 0, &out, 1) == WILL_OK && out == values[i]);
        assert(will_mem_read(nodes[1].memory, refs[i], 0, &out, 1) == WILL_ERR_REJECTED);
    }
}

static void test_direct_vote(bool reorder) {
    master = 2;
    size = 4;
    for (unsigned id = 1; id <= size; ++id)
        managed_node(id, 1);
    advance(900);
    will_mem_ref_t ref;
    wdsm_result_t done = {0};
    uint8_t data[64];
    memset(data, 0xb7, sizeof(data));
    assert(will_mem_alloc(nodes[1].memory, sizeof(data), &ref, 1500,
                          wdsm_done, &done) == WILL_OK);
    advance(400);
    assert(done.calls == 1 && done.status == WILL_OK && !done.page);
    assert(will_mem_write(nodes[1].memory, ref, 0, data, sizeof(data)) == WILL_OK);
    trace_move = true;
    delay_source_prepare = reorder;
    if (reorder) duplicate_type = WILL_WCP_PREPARE;
    if (!reorder) {
        /* Even after receiving READY the leader must wait for the source. */
        drop_src = 1;
        drop_forever = WILL_WCP_VOTE;
    }
    done = (wdsm_result_t){0};
    assert(will_mem_acquire(nodes[3].memory, ref, 1500, wdsm_done, &done) == WILL_OK);
    if (!reorder) {
        for (unsigned elapsed = 0; elapsed < 120 && !ready_reports; ++elapsed)
            advance(1);
        advance(5);
        assert(!done.calls && ready_reports && source_votes && target_votes);
        assert(will_txn_page_state(nodes[master].txn, 0) == WILL_TXN_PREPARING);
        for (unsigned id = 1; id <= 3; id += 2)
            assert(will_mem_write(nodes[id].memory, ref, 0, data, 1) == WILL_ERR_BUSY);
        drop_src = drop_forever = 0;
    }
    advance(600);
    assert(done.calls == 1 && done.status == WILL_OK && !done.page);
    assert(target_votes && source_votes && ready_reports && batches == 1);
    assert(!transfers && source_prepares);
    check_object(ref, 3, 2, data, sizeof(data));
}

/* The requester can time out before its combined copy arrives. Once voted,
 * however, only a decision can release staging. Neither case may publish. */
static void test_staged_move(void) {
    master = 1;
    size = 2;
    wide = true;
    managed_page = 4096;
    managed_node(1, 1);
    managed_node(2, 1);
    advance(900);
    will_wdsm_memory_t *a = nodes[1].memory, *b = nodes[2].memory;
    will_mem_ref_t ref;
    wdsm_result_t r = {0};
    uint8_t data[4096], out[4096];
    memset(data, 0x5e, sizeof(data));
    assert(will_mem_alloc(a, sizeof(data), &ref, 500, wdsm_done, &r) == WILL_OK);
    advance(300);
    assert(r.calls == 1 && r.status == WILL_OK);
    assert(will_mem_write(a, ref, 0, data, sizeof(data)) == WILL_OK);

    const unsigned blocked_types[] = {WILL_WCP_MOVE_PREPARED, WILL_WCP_VOTE,
                                      WILL_WCP_MOVE_READY};
    for (unsigned i = 0; i < 3; ++i) {
        r = (wdsm_result_t){0};
        drop_forever = blocked_types[i];
        unsigned before = combined_frames;
        assert(will_mem_acquire(b, ref, 150, wdsm_done, &r) == WILL_OK);
        will_wdsm_stats_t stats;
        will_wdsm_stats(b, &stats);
        assert(stats.allocated_pages == 1);
        advance(70);
        assert(!r.calls && combined_frames > before);
        assert(will_mem_write(a, ref, 0, data, 1) != WILL_OK);
        assert(will_mem_write(b, ref, 0, data, 1) != WILL_OK);
        advance(450);
        drop_forever = 0;
        assert(r.calls == 1 && r.status != WILL_OK);
        will_wdsm_stats(b, &stats);
        assert(!stats.allocated_pages);
        assert(will_mem_read(a, ref, 0, out, sizeof(out)) == WILL_OK);
        assert(!memcmp(data, out, sizeof(data)));
    }
    r = (wdsm_result_t){0};
    duplicate_type = WILL_WCP_MOVE_PREPARED;
    delay_fragment = 0;
    assert(will_mem_acquire(b, ref, 600, wdsm_done, &r) == WILL_OK);
    advance(800);
    assert(r.calls == 1 && r.status == WILL_OK);
    assert(will_mem_read(b, ref, 0, out, sizeof(out)) == WILL_OK);
    assert(!memcmp(data, out, sizeof(data)));
    assert(will_mem_write(a, ref, 0, data, 1) != WILL_OK);
}
