/* Included only by the dedicated network snapshot build. */
enum { PAIRS = 100, SKIP = 4 };
static const will_range_t fields[] = {{0,4}, {16,4}, {32,4}};
static unsigned turn, remaining, seen;

static bool vector_turn(void) {
    return ((turn ^ (turn >> 1)) & 1) != 0; /* AB BA */
}

static void snapshot_done(will_status_t status, void *ctx) {
    int64_t us = esp_timer_get_time() - sent;
    unsigned bit = 1u << (uintptr_t)ctx;
    if (status || !remaining || (seen & bit)) { finish(-41); return; }
    seen |= bit;
    if (--remaining) return;
    for (unsigned j = 0; j < 12; ++j)
        if (buf[j] != (uint8_t)((fields[j/4].offset + j%4)*31 + 17)) {
            finish(-42);
            return;
        }
    if (turn >= 2*SKIP) {
        sample_t *r = &samples[used++];
        r->name = vector_turn() ? "vector" : "batch";
        r->index = turn/2 - SKIP;
        r->us = us;
        will_wcp_stats_t cur;
        will_wcp_stats(will_runtime_transport(rt), &cur);
        r->retry = cur.retries - txn.retries;
        r->tx = cur.tx_frames - txn.tx_frames;
        r->rx = cur.rx_frames - txn.rx_frames;
    }
    ++turn;
    pending = false;
}

static will_status_t snapshot_start(will_wdsm_memory_t *m) {
    memset(buf, 0, 12);
    seen = 0;
    remaining = vector_turn() ? 1 : 3;
    sent = esp_timer_get_time();
    if (vector_turn())
        return will_mem_fetchv(m, ref, fields, 3, buf, 12, 5000, snapshot_done, NULL);
    for (unsigned j = 0; j < 3; ++j) {
        will_status_t rc = will_mem_fetch(m, ref, fields[j].offset, buf + 4*j, 4,
                                          5000, snapshot_done, (void *)(uintptr_t)j);
        if (rc) return rc;
    }
    return WILL_OK;
}
