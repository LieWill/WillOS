/* A/B and B/A alternate by round trip. A pair uses the same page per direction. */
#ifndef BENCH_PEER
static bool sparse_turn(unsigned index) {
    return ((index ^ (index >> 1)) & 1) != 0;
}
#endif

static uint8_t page_byte(unsigned index, unsigned source, unsigned offset) {
    unsigned seed = index / 2 + 17 * source;
    if (((offset / 64 + seed) % 4) != 0)
        return 0;
    return (uint8_t)(offset * 31 + seed);
}

static void set_source(will_wdsm_memory_t *m, unsigned index) {
    for (unsigned i = 0; i < SIZE; ++i)
        buf[i] = page_byte(index, id, i);
    if (will_mem_write(m, ref, 0, buf, SIZE)) {
        finish(-51);
        return;
    }
#ifdef BENCH_PEER
    will_wdsm_sparse_send(m, false);
#else
    will_wdsm_sparse_send(m, sparse_turn(index));
#endif
}

static void migration_result(int64_t us) {
    will_wdsm_memory_t *m = will_runtime_memory(rt);
    if (will_mem_read(m, ref, 0, buf, SIZE)) { finish(-52); return; }
    for (unsigned i = 0; i < SIZE; ++i)
        if (buf[i] != page_byte(moves, 3-id, i)) { finish(-53); return; }
    if (moves >= 4)
#ifdef BENCH_PEER
        record("peer", SIZE, 1, moves-4, us, true);
#else
        record(sparse_turn(moves) ? "sparse" : "raw", SIZE, 1, moves-4, us, true);
#endif
    set_source(m, id == 1 ? moves : moves+1);
    ++moves;
}
