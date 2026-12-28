/* Idealized 1 ms discrete shared channel, fixed 6 Mbps, 0.2 ms allowance
 * per transmitted frame. Rotating first contender, no collisions or
 * hidden terminals. Compare identical useful bytes and retry policy.
 * Only a model: no real PHY, MAC backoff or flash timing. */
typedef struct {
    unsigned attempts, failed, retry_delay;
    uint64_t retry, passed_at;
    bool pending, passed;
} serial_op_t;

static void serial_read_done(will_status_t status, void *ctx) {
    serial_op_t *op = ctx;
    op->pending = false;
    op->passed = status == WILL_OK;
    if (op->passed) op->passed_at = now;
    if (!op->passed) {
        ++op->failed;
        op->retry = now + op->retry_delay;
    }
}

static void serial_move_done(will_status_t status, will_page_id_t page, void *ctx) {
    (void)page;
    serial_read_done(status, ctx);
}

static uint64_t serial_retries(void) {
    uint64_t total = 0;
    for (unsigned i = 1; i <= size; ++i) {
        will_wcp_stats_t s;
        will_wcp_stats(nodes[i].wcp, &s);
        total += s.retries;
    }
    return total;
}

static bool serial_drained(will_txn_t *const *directory) {
    if (count || now < air_until)
        return false;
    for (unsigned i = 1; i <= size; ++i) {
        will_wcp_stats_t s;
        will_wcp_stats(nodes[i].wcp, &s);
        if (s.queue_depth[0] || s.queue_depth[1] || s.queue_depth[2] ||
            !will_txn_ready(directory[i]))
            return false;
    }
    return true;
}

/* Zero initialization keeps previously registered workloads identical. */
static will_time_sync_policy_t serial_time_policy;
static void test_serial_channel(const char *which, bool runtime_mode) {
    serial_model = true;
    size = 8;
    master = 2;
    wide = true;
    managed_page = 4096;
    will_wdsm_memory_t *memory[9] = {0};
    will_txn_t *directory[9] = {0};
    for (uint8_t i = 1; i <= size; ++i) {
        if (runtime_mode) {
            will_runtime_config_t config = {
                .master = master, .roster = 0xff, .base = 0x10000000,
                .page_size = managed_page, .network = node_config(i, 1, false),
            };
            config.network.time_sync_policy = serial_time_policy;
            nodes[i].runtime = will_runtime_open(&config);
            assert(nodes[i].runtime);
            nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
            memory[i] = will_runtime_memory(nodes[i].runtime);
            directory[i] = will_runtime_txn(nodes[i].runtime);
        } else {
            managed_node(i, 1);
            memory[i] = nodes[i].memory;
            directory[i] = nodes[i].txn;
        }
    }
    advance(6000);
    bool single_read = !strcmp(which, "serial_single_fetch");
    bool single_move = !strcmp(which, "serial_single_move");
    bool mixed = !single_read && !single_move;
    unsigned pages = mixed ? 4 : 1;
    unsigned move_goal = single_read ? 0 : mixed ? 3 : 1;
    unsigned read_goal = single_move ? 0 : mixed ? 21 : 1;
    static uint8_t expected[4][4096], out[21][4096];
    will_mem_ref_t refs[4];
    for (unsigned i = 0; i < pages; ++i) {
        wdsm_result_t alloc = {0};
        memset(expected[i], 0x42 + i, sizeof expected[i]);
        assert(will_mem_alloc(memory[1], sizeof expected[i], &refs[i], 4000,
                              wdsm_done, &alloc) == WILL_OK);
        advance(1000);
        assert(alloc.calls == 1 && alloc.status == WILL_OK && alloc.page == i);
        assert(will_mem_write(memory[1], refs[i], 0, expected[i],
                              sizeof expected[i]) == WILL_OK);
    }
    if (!mixed)
        advance(250);
    serial_op_t writes[3] = {0}, reads[21] = {0};
    for (unsigned i = 0; i < move_goal; ++i)
        writes[i].retry_delay = 100 + 37 * i;
    for (unsigned i = 0; i < read_goal; ++i)
        reads[i].retry_delay = 100 + 7 * i;
    uint64_t start = now, retrans0 = serial_retries();
    uint64_t partial0 = air_until > now ? air_until - now : 0;
    air_busy = air_frames = air_bytes = 0;
    memset(air_types, 0, sizeof air_types);
    memset(air_type_bytes, 0, sizeof air_type_bytes);
    memset(air_first, 0, sizeof air_first);
    memset(air_last, 0, sizeof air_last);
    unsigned moved = 0, fetched = 0, peak = 0;
    uint64_t move_end = 0, fetch_end = 0;
    for (unsigned iter = 0; iter < 20000; ++iter) {
        for (unsigned i = 0; i < move_goal; ++i) {
            serial_op_t *op = &writes[i];
            if (op->passed || op->pending || now < op->retry)
                continue;
            ++op->attempts;
            op->pending = true;
            will_status_t st = will_mem_acquire(memory[i + 3], refs[i], 4000,
                                                serial_move_done, op);
            if (st != WILL_OK)
                serial_read_done(st, op);
        }
        for (unsigned i = 0; i < read_goal; ++i) {
            serial_op_t *op = &reads[i];
            if (op->passed || op->pending || now < op->retry)
                continue;
            ++op->attempts;
            op->pending = true;
            unsigned peer = mixed ? i / 3 + 2 : 3;
            will_status_t st = will_mem_fetch(memory[peer], refs[pages - 1], 0, out[i],
                                              sizeof out[i], 4000, serial_read_done, op);
            if (st != WILL_OK)
                serial_read_done(st, op);
        }
        advance(1);
        moved = fetched = 0;
        unsigned preparing = 0;
        for (unsigned i = 0; i < move_goal; ++i) {
            moved += writes[i].passed;
            preparing += will_txn_page_state(directory[master], i) == WILL_TXN_PREPARING;
        }
        if (preparing > peak)
            peak = preparing;
        for (unsigned i = 0; i < read_goal; ++i)
            fetched += reads[i].passed;
        if (moved == move_goal && !move_end && move_goal)
            move_end = now - start;
        if (fetched == read_goal && !fetch_end && read_goal)
            fetch_end = now - start;
        if (moved == move_goal && fetched == read_goal)
            break;
    }
    uint64_t elapsed = now - start;
    uint64_t busy = air_busy + partial0 - (air_until > now ? air_until - now : 0);
    uint64_t frames_at_done = air_frames;
    uint64_t retries_at_done = serial_retries() - retrans0;
    unsigned attempts = 0, fail = 0;
    for (unsigned i = 0; i < move_goal; ++i) {
        attempts += writes[i].attempts;
        fail += writes[i].failed;
        if (writes[i].passed) {
            uint8_t actual[4096];
            assert(will_mem_read(memory[i + 3], refs[i], 0, actual, sizeof actual) == WILL_OK);
            assert(!memcmp(expected[i], actual, sizeof actual));
        }
    }
    for (unsigned i = 0; i < read_goal; ++i) {
        attempts += reads[i].attempts;
        fail += reads[i].failed;
        if (reads[i].passed)
            assert(!memcmp(expected[pages - 1], out[i], sizeof out[i]));
    }
    for (unsigned i = 0; i < 3000 && !serial_drained(directory); ++i)
        advance(1);
    printf("%s: moves=%u/%u fetch=%u/%u verified=%uB done=%llums drain=%llums "
           "busy=%llums util=%.2f%% attempts=%u failed=%u frames_done=%llu "
           "frames_drain=%llu wire_bytes=%llu retries_done=%llu retries_drain=%llu "
           "move_end=%llu fetch_end=%llu peak=%u goodput=%.2fKiB/s\n",
           which, moved, move_goal, fetched, read_goal, (moved + fetched) * 4096,
           (unsigned long long)elapsed, (unsigned long long)(now-start),
           (unsigned long long)busy, 100.0 * busy / elapsed, attempts, fail,
           (unsigned long long)frames_at_done, (unsigned long long)air_frames,
           (unsigned long long)air_bytes, (unsigned long long)retries_at_done,
           (unsigned long long)(serial_retries()-retrans0),
           (unsigned long long)move_end, (unsigned long long)fetch_end, peak,
           4000.0 * (moved+fetched) / elapsed);
    printf("frame_types (id:frames/wire-bytes/first-last_ms):");
    for (unsigned i = 1; i < WILL_WCP_TYPE_COUNT; ++i)
        if (air_types[i])
            printf(" %u:%llu/%llu/%lld-%lld", i, (unsigned long long)air_types[i],
                   (unsigned long long)air_type_bytes[i],
                   (long long)(air_first[i]-start), (long long)(air_last[i]-start));
    puts("");
    if (mixed) {
        for (unsigned peer=2;peer<=size;++peer) {
            uint64_t first=UINT64_MAX, last=0;
            unsigned complete=0;
            for (unsigned i=0;i<read_goal;++i)
                if (i/3+2==peer && reads[i].passed) {
                    uint64_t age=reads[i].passed_at-start;
                    if (age<first) first=age;
                    if (age>last) last=age;
                    ++complete;
                }
            printf("serial_peer,%u,fetch=%u,first_ms=%llu,last_ms=%llu\n",peer,complete,
                (unsigned long long)(complete?first:0),(unsigned long long)last);
        }
    }
    assert(moved == move_goal && fetched == read_goal);
    assert(serial_drained(directory));
    if (runtime_mode)
        for (uint8_t i = 1; i <= size; ++i) {
            assert(will_runtime_close(nodes[i].runtime) == WILL_OK);
            nodes[i].runtime = NULL;
            nodes[i].wcp = NULL;
        }
}
