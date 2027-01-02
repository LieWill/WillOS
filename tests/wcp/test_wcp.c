#include "cluster.h"
#include "sched_fake.h"
#include "selftest.h"
#include "willos/dthread/service.h"
#include "willos/dthread/wcp_adapter.h"
#include "willos/mm/local.h"
#include "willos/mmu/window.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/wcp_adapter.h"
#include "willos/wdsm/memory.h"
#include "willos/wdsm/wcp_adapter.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include "../../firmware/components/will_wdsm/src/peer_serial.h"

typedef struct {
    will_wcp_t *wcp;
    will_wcp_rpc_t *rpc;
    will_txn_t *txn;
    will_runtime_t *runtime;
    will_gaddr_space_t *addresses;
    will_wdsm_memory_t *memory;
    uint8_t id;
    unsigned received, provider_calls, opened, closed;
    uint64_t latency;
    int32_t drift_ppm;
} node_t;
typedef struct {
    uint8_t src, dst, data[WILL_WCP_MAX_FRAME];
    size_t length;
    uint64_t due;
} packet_t;

static node_t nodes[WILL_WCP_MAX_NODES+1];
static will_wcp_selftest_t board_tests[WILL_WCP_MAX_NODES+1];
static bool board_mode, wide, mixed;
static uint16_t taken_cap_mask;
static bool taken_first_busy;
static bool nine_no_timeslots, nine_candidate, nine_bidi_candidate;
static unsigned max_fragments, max_bytes, rpc_frames, busy_reports;
static unsigned preflight_node, preflight_type;
static bool initial_credit_wait;
static bool fake_can_send_lane(void *ctx, uint8_t lane, uint8_t type) {
    (void)lane;
    return ((node_t *)ctx)->id != preflight_node || type != preflight_type;
}
static bool fake_credit_waiting(void *ctx,uint8_t lane,uint8_t type) {
    return lane!=UINT8_MAX && !fake_can_send_lane(ctx,lane,type);
}

static uint8_t master, isolated, block_view_to;
static cluster_test_t cluster_tests[WILL_WCP_MAX_NODES+1];
static packet_t packets[256], saved, saved_broadcast;
static unsigned receipt_proof_hold_src, receipt_proof_hold_dst;
static packet_t receipt_proof_held;
static will_mem_ref_t receipt_proof_ref;
static bool receipt_proof_monitor;
static uint64_t receipt_proof_checks;
static unsigned size, count, drops, duplicate_type, drop_type, drop_forever,
    drop_src, blocked;
static uint64_t now;
static bool serial_model;
static unsigned pressure_multi_drop;
static uint64_t air_until, air_busy, air_frames, air_bytes;
static unsigned receipt_credit_block;
static bool fake_receipt_credit_ready(void *ctx) {
    const node_t *n=ctx;
    return n->id!=receipt_credit_block && (!serial_model || now>=air_until);
}
static uint64_t air_types[WILL_WCP_TYPE_COUNT], air_type_bytes[WILL_WCP_TYPE_COUNT];
static uint64_t air_first[WILL_WCP_TYPE_COUNT], air_last[WILL_WCP_TYPE_COUNT];
static bool trace_move, delay_source_prepare, hold_third_vote;
static unsigned target_votes, source_votes, source_prepares;
static unsigned traffic, data_frames, failure_messages;
static bool fail_sync, fail_reopen;
static int missing_fragment = -1;
static uint8_t batch_prefix[20];
static uint32_t batch_id;
static bool hide_commit, capture_batch;
static bool capture_peer_acquire;
static uint8_t acquire_body[32];
static uint32_t acquire_transaction;
/* P2P business ids captured only at successful simulated radio admission. */
static bool fifo_capture;
static uint32_t fifo_ids[8];
static uint8_t fifo_pages[8];
static unsigned fifo_count;
bool __real_will_mmu_sync(will_mmu_window_t *, unsigned);
bool __real_will_mmu_access(will_mmu_window_t *, unsigned, bool);

bool __wrap_will_mmu_sync(will_mmu_window_t *window, unsigned page) {
    if (fail_sync) {
        fail_sync = false;
        return false;
    }
    return __real_will_mmu_sync(window, page);
}

bool __wrap_will_mmu_access(will_mmu_window_t *window, unsigned page, bool enable) {
    if (enable && fail_reopen) {
        fail_reopen = false;
        return false;
    }
    return __real_will_mmu_access(window, page, enable);
}
#ifdef CONFIG_WILL_CLUSTER_NINE
#include "peer_nine_link.inc"
#endif
static unsigned combined_frames;
static unsigned transfers, batches, payload, ready_reports, fragments[64];
static unsigned managed_page = 4096;
static unsigned delay_fragment = 64;
static uint8_t sample[WILL_WCP_MAX_MESSAGE];

static void mac(uint8_t *out, uint8_t id) {
    const uint8_t address[6] = {2, 1, 0, 0, 0, id};
    memcpy(out, address, sizeof(address));
}

static will_wcp_status_t open_link(void *ctx, size_t *limit) {
    ++((node_t *)ctx)->opened;
    *limit = wide && (!mixed || ((node_t *)ctx)->id == 1) ? 1470 : 250;
    return WILL_WCP_OK;
}

static void close_link(void *ctx) { ++((node_t *)ctx)->closed; }

static bool hmac(void *ctx, const uint8_t *key, size_t key_length,
                 const uint8_t *data, size_t length, uint8_t digest[32]) {
    (void)ctx;
    unsigned written = 0;
    return HMAC(EVP_sha256(), key, (int)key_length, data, length, digest,
                &written) &&
           written == 32;
}

static will_wcp_status_t send_frame(void *ctx, const uint8_t address[6],
                                    const uint8_t *data, size_t length) {
    node_t *node = ctx;
    will_wcp_header_t h;
    size_t header;
    assert(will_wcp_inspect(data, length, &h, &header));
    if (taken_first_busy && h.type==WILL_WCP_P2P_TAKEN && !h.dst) {
        taken_first_busy=false; return WILL_WCP_BUSY;
    }
#ifdef CONFIG_WILL_CLUSTER_NINE
    if (nine_drop(&h,data,length)) return WILL_WCP_OK;
#endif
    if (serial_model) {
        if (now < air_until)
            return WILL_WCP_BUSY;
        uint64_t ticks = (length * 8 + 1200 + 5999) / 6000;
        air_until = now + ticks;
        air_busy += ticks;
        ++air_frames;
        air_bytes += length;
        if (!air_types[h.type]++)
            air_first[h.type] = now;
        air_last[h.type] = now;
        air_type_bytes[h.type] += length;
    }
    if (pressure_multi_drop && h.type==WILL_WCP_ECHO && h.count>1 && h.fragment==1) { --pressure_multi_drop; return WILL_WCP_OK; }
    if (capture_peer_acquire && h.type==WILL_WCP_P2P_ACQUIRE && h.src==3 && h.dst==2 &&
        h.length==sizeof(acquire_body) && !acquire_transaction) {
        memcpy(acquire_body,data+header,sizeof(acquire_body));
        acquire_transaction=h.transaction;
    }
    if(fifo_capture && h.type==WILL_WCP_P2P_ACQUIRE && h.src==3 && h.dst==2){
        bool seen=false;
        for(unsigned i=0;i<fifo_count;++i)if(fifo_ids[i]==h.transaction)seen=true;
        if(!seen){
            assert(fifo_count<sizeof(fifo_ids)/sizeof(fifo_ids[0]));
            fifo_ids[fifo_count]=h.transaction;
            fifo_pages[fifo_count++]=data[header];
        }
    }
    if (h.type == WILL_WCP_MOVE_PREPARED) ++combined_frames;
    if (h.type == WILL_WCP_MOVE_DATA) {
        data_frames++;
        if (missing_fragment == h.fragment) {
            missing_fragment = -1;
            return WILL_WCP_OK;
        }
        if (capture_batch && !h.fragment && !batch_id) {
            memcpy(batch_prefix, data + header, sizeof(batch_prefix));
            batch_id = h.transaction;
        }
    }
    if (h.type == WILL_WCP_MOVE_FAILED)
        failure_messages++;
    if (hide_commit && h.type == WILL_WCP_COMMIT && h.dst == 1)
        return WILL_WCP_OK;
    if (h.type == WILL_WCP_ACK || h.type == WILL_WCP_NACK || h.type >= WILL_WCP_VIEW)
        traffic++;
    if (h.type == WILL_WCP_TASK_CREATE || h.type == WILL_WCP_TASK_RESULT ||
        h.type == WILL_WCP_ACK || h.type == WILL_WCP_CANCEL)
        ++rpc_frames;
    if (h.type == WILL_WCP_WINDOW && h.length == 9 &&
        !will_wcp_read_le(data + header + 1, 8))
        ++busy_reports;
    if (h.count > max_fragments)
        max_fragments = h.count;
    if (length > max_bytes)
        max_bytes = length;
    assert(h.src == node->id && (h.dst ? h.dst == address[5] :
           !memcmp(address, (uint8_t[6]){255,255,255,255,255,255}, 6)));
    if (trace_move && h.type == WILL_WCP_PREPARE && h.dst == 1)
        ++source_prepares;
    if (trace_move && h.type == WILL_WCP_MOVE_TRANSFER) {
        assert(h.src == master && h.dst == 1 &&
               (h.flags & 3) == WILL_WCP_P0);
        ++transfers;
    }
    if (trace_move && h.type == WILL_WCP_VOTE) {
        target_votes += h.src == 3;
        source_votes += h.src == 1;
    }
    if (trace_move && h.type == WILL_WCP_MOVE_DATA) {
        assert((managed_page == 4096 ? source_prepares : transfers) && h.src == 1 && h.dst == 3 &&
               (h.flags & 3) == (managed_page > 4096 ? WILL_WCP_P2 : WILL_WCP_P1));
        batches += h.fragment == 0;
        ++fragments[h.fragment];
        payload += h.length;
    }
    if (trace_move && h.type == WILL_WCP_MOVE_READY) {
        assert(batches && h.src == 3 && h.dst == master &&
               (h.flags & 3) == WILL_WCP_P0);
        ++ready_reports;
    }
    if (hold_third_vote && h.src == 3 &&
        (h.type == WILL_WCP_VOTE || h.type == WILL_WCP_VOTE_BATCH))
        return WILL_WCP_OK;
    if ((isolated && (isolated == h.src || isolated == h.dst)) ||
        (h.type == WILL_WCP_VIEW && h.dst == block_view_to))
        return WILL_WCP_OK;
    if (board_mode)
        will_wcp_link_stats(node->wcp, 1, 0, 0);
    if (blocked == h.src && h.type >= WILL_WCP_STATUS)
        return WILL_WCP_BUSY;
    bool dropped =
        (!drop_src || drop_src == h.src) &&
        (h.type == drop_forever || (h.type == drop_type && drops &&
                                    (delay_fragment == 64 || h.count > 1)));
    if (dropped) {
        if (h.type == drop_type && drops)
            --drops;
        return WILL_WCP_OK;
    }
    assert(count + 2 < sizeof(packets) / sizeof(packets[0]));
    packet_t *p = &packets[count++];
    *p = (packet_t){
        .src = h.src, .dst = h.dst, .length = length, .due = serial_model ? air_until : now + 3};
    memcpy(p->data, data, length);
    if (!h.dst) saved_broadcast = *p;
#ifdef CONFIG_WILL_CLUSTER_NINE
    nine_delay(p,&h);
#endif
    if (h.count > 1 && h.fragment == delay_fragment)
        p->due += 27;
    if (delay_source_prepare && h.type == WILL_WCP_PREPARE && h.dst == 1)
        p->due += 23;
    if (h.type == WILL_WCP_ECHO && h.count == 1)
        saved = *p;
    if (h.type == duplicate_type && h.fragment == 0) {
        packet_t *copy = &packets[count++];
        *copy = *p;
        copy->due += 13;
    }
    return WILL_WCP_OK;
}

static uint64_t clock_ms(const node_t *n) {
    return n->latency + now + now * n->drift_ppm / 1000000;
}

static void receipt_proof_observe(void) {
    if(!receipt_proof_monitor)return;
    unsigned readable=0;
    for(unsigned id=1;id<=size;++id){
        uint8_t byte=0;
        if(nodes[id].memory && will_mem_read(nodes[id].memory,receipt_proof_ref,0,&byte,1)==WILL_OK){
            assert(byte==19);++readable;
        }
    }
    assert(readable<=1);++receipt_proof_checks;
}
static void advance(unsigned duration) {
    for (unsigned t = 0; t < duration; ++t) {
        ++now;
        for (unsigned turn = 0; turn < size; ++turn) {
            unsigned id = (serial_model ? (now + turn) % size : turn) + 1;
            node_t *n = &nodes[id];
            if (!n->wcp)
                continue;
            will_wcp_poll(n->wcp, clock_ms(n));
            if (n->runtime)
                will_runtime_update(n->runtime, clock_ms(n));
            if (n->txn)
                will_txn_poll(n->txn, clock_ms(n));
            if (n->addresses)
                will_gaddr_poll(n->addresses, clock_ms(n));
            if (n->memory)
                will_wdsm_memory_poll(n->memory, clock_ms(n));
            if (n->rpc)
                will_wcp_rpc_poll(n->rpc, clock_ms(n));
            receipt_proof_observe();
#ifdef CONFIG_WILL_CLUSTER_NINE
            nine_observe();
#endif
        }
        for (unsigned i = 0; i < count;) {
            if (packets[i].due > now) {
                ++i;
                continue;
            }
            packet_t p = packets[i];
            packets[i] = packets[--count];
            uint8_t address[6];
            mac(address, p.src);
#ifdef CONFIG_WILL_CLUSTER_NINE
            if (p.dst && nine_cut_link(p.src,p.dst)) { ++nf.cut_drops; nine_observe(); continue; }
#endif
            if (p.dst) {
                will_wcp_receive(nodes[p.dst].wcp, address, p.data, p.length);
                receipt_proof_observe();
            } else {
                for (unsigned dst = 1; dst <= size; ++dst) {
                    if (dst == p.src || dst == isolated || p.src == isolated) continue;
                    if (dst==receipt_proof_hold_dst && p.src==receipt_proof_hold_src) {
                        will_wcp_header_t h;size_t head;
                        assert(will_wcp_inspect(p.data,p.length,&h,&head));
                        if (h.type==WILL_WCP_P2P_TAKEN) {
                            receipt_proof_held=p;
                            continue; /* only lose the genuine observer's copy */
                        }
                    }
#ifdef CONFIG_WILL_CLUSTER_NINE
                    if (nine_cut_link(p.src, dst)) { ++nf.cut_drops; continue; }
                    will_wcp_header_t bh; size_t bh_size;
                    assert(will_wcp_inspect(p.data, p.length, &bh, &bh_size));
                    if (nf.active && nf.block_taken_observers && bh.type == WILL_WCP_P2P_TAKEN &&
                        bh.src == 9 && dst != 2) continue;
                    if (nf.active && nf.type && nf.dst == dst && bh.type == nf.type &&
                        (!nf.src || nf.src == bh.src)) {
                        ++nf.forced; if (nf.skip_once) nf.type = 0; continue;
                    }
#endif
                    will_wcp_receive(nodes[dst].wcp, address, p.data, p.length);
                    receipt_proof_observe();
#ifdef CONFIG_WILL_CLUSTER_NINE
                    nine_observe();
#endif
                }
            }
#ifdef CONFIG_WILL_CLUSTER_NINE
            nine_observe();
#endif
        }
        if (board_mode)
            for (unsigned id = 1; id <= size; ++id)
                will_wcp_selftest_tick(nodes[id].wcp, clock_ms(&nodes[id]),
                                       &board_tests[id]);
        if (cluster_tests[1].txn)
            for (unsigned id = 1; id <= size; ++id)
                cluster_tick(nodes[id].wcp, clock_ms(&nodes[id]),
                             &cluster_tests[id]);
    }
}

static bool receive_sample(will_wcp_t *wcp, const will_wcp_message_t *msg,
                           void *ctx) {
    (void)wcp;
    node_t *n = ctx;
    assert(msg->length <= sizeof(sample));
    assert(!memcmp(sample, msg->data, msg->length));
    ++n->received;
    return true;
}

static will_wcp_config_t node_config(unsigned id, uint64_t epoch,
                                     bool wrong_key) {
    node_t *n = &nodes[id];
    n->id = id;
    n->latency = 10 * id;
    n->drift_ppm = id * 500;
    will_wcp_config_t c = {.local_id = id,
                           .epoch = epoch,
                           .secure = true,
                           .multi_fragment = nine_candidate,
                           .multifrag_policy = nine_bidi_candidate ? WILL_WCP_MULTIFRAG_BIDI :
                               nine_candidate ? WILL_WCP_MULTIFRAG_ADAPTIVE : 0,
                           .control_bundle = nine_candidate,
                           .credit_wait = initial_credit_wait,
                           .p2p_taken_ack=(taken_cap_mask & (1u << id))!=0,
                           .heartbeat_ms = serial_model ? 1000 : 120,
                           .retry_ms = wide ? 0 : 45,
                           .time_reference = 1,
                           .timeslots = !nine_no_timeslots && !serial_model && size >= 4,
                           .slot_count = size,
                           .transport = {.open = open_link,
                                         .close = close_link,
                                         .send = send_frame,
                                         .hmac = hmac,
                                         .can_send_lane = fake_can_send_lane,
                                         .credit_waiting = fake_credit_waiting,
                                         .control_credit_ready = fake_receipt_credit_ready,
                                         .ctx = n}};
    for (unsigned j = 1; j <= size; ++j) {
        if (j == id)
            continue;
        will_wcp_peer_t *p = &c.peers[c.peer_count++];
        p->id = j;
        p->encrypted = true;
        mac(p->mac, j);
        p->lmk[0] = id < j ? id : j;
        p->lmk[1] = id > j ? id : j;
        p->lmk[2] = wrong_key ? 1 : 0;
    }
    if (master) {
        assert(!will_member_configure_mesh(&c, 0, (1u << size) - 1));
        assert(will_member_configure_mesh(&c, master, (1u << size) - 1));
        assert(c.time_reference == master);
        for (size_t k = 0; k < c.peer_count; k++)
            assert(c.peers[k].role == (c.peers[k].id == master
                                           ? WILL_WCP_ROLE_COORDINATOR
                                           : WILL_WCP_ROLE_WORKER));
        will_wcp_config_t missing = c;
        --missing.peer_count;
        assert(!will_member_configure_mesh(&missing, master, (1u << size) - 1));
    }
    return c;
}

static void start_node(unsigned id, uint64_t epoch, bool wrong_key) {
    will_wcp_config_t c = node_config(id, epoch, wrong_key);
    node_t *n = &nodes[id];
    if (board_mode)
        assert(will_wcp_selftest_configure(&board_tests[id], &c));
    n->wcp = will_wcp_create(&c);
    assert(n->wcp && will_wcp_start(n->wcp) == WILL_WCP_OK);
    if (board_mode)
        assert(will_wcp_selftest_attach(&board_tests[id], n->wcp));
    else
        assert(will_wcp_register(n->wcp, WILL_WCP_ECHO, receive_sample, n));
}

static void start_network(unsigned total) {
    size = total;
    for (unsigned id = 1; id <= total; ++id)
        start_node(id, 1, false);
    for (size_t i = 0; i < sizeof(sample); ++i)
        sample[i] = i * 17u;
    advance(650);
    for (unsigned id = 1; id <= total; ++id)
        for (unsigned peer = 1; peer <= total; ++peer) {
            if (peer == id)
                continue;
            will_wcp_node_status_t state;
            assert(will_wcp_node_status(nodes[id].wcp, peer, &state) &&
                   state.online);
        }
}

typedef struct {
    unsigned calls;
    will_wcp_status_t status;
} completion_t;
static void done(will_wcp_status_t status, void *ctx) {
    completion_t *c = ctx;
    ++c->calls;
    c->status = status;
}

static void test_codec(void) {
    uint8_t data[64] = {0};
    will_wcp_header_t h = {.type = WILL_WCP_ECHO,
                           .flags = WILL_WCP_RELIABLE,
                           .src = 1,
                           .dst = 8,
                           .count = 1,
                           .sequence = 0x90acfe12,
                           .transaction = 9,
                           .epoch = 22,
                           .target_epoch = 5};
    assert(will_wcp_encode(data, sizeof(data), &h) && data[8] == 0x12 &&
           data[11] == 0x90);
    will_wcp_header_t decoded;
    assert(will_wcp_decode(data, WILL_WCP_HEADER, &decoded));
    assert(data[2] == WILL_WCP_VERSION);
    for (unsigned version = 0; version <= 255; ++version) {
        if (version == WILL_WCP_VERSION)
            continue;
        data[2] = (uint8_t)version;
        assert(!will_wcp_decode(data, WILL_WCP_HEADER, &decoded));
    }
    data[2] = WILL_WCP_VERSION;
    assert(will_wcp_decode(data, WILL_WCP_HEADER, &decoded));
    assert(decoded.sequence == h.sequence && decoded.transaction == 9 &&
           decoded.target_epoch == 5);
    for (size_t length = 0; length < sizeof(data); ++length)
        if (length != WILL_WCP_HEADER)
            assert(!will_wcp_decode(data, length, &decoded));
    for (unsigned index = 0; index < WILL_WCP_HEADER; ++index) {
        uint8_t before = data[index];
        data[index] = 255;
        if (index < 8 || index >= 32)
            assert(!will_wcp_decode(data, WILL_WCP_HEADER, &decoded));
        data[index] = before;
    }
}

static void test_wide_contention(void) {
    wide = true;
    start_network(4);
    /* Hold one fragment from each sender until both assembly slots fill. */
    delay_fragment = 2;
    completion_t results[3] = {0};
    const will_wcp_options_t options = {.reliable = true, .priority = WILL_WCP_P0};
    for (unsigned i = 0; i < 3; ++i)
        assert(will_wcp_send(nodes[i + 1].wcp, 4, WILL_WCP_ECHO, sample,
                             sizeof(sample), &options, done, &results[i],
                             NULL) == WILL_WCP_OK);
    advance(500);
    will_wcp_stats_t stats;
    will_wcp_stats(nodes[4].wcp, &stats);
    assert(busy_reports && stats.reassembly_peak == 2 && !stats.reassembly_used);
    assert(nodes[4].received == 3);
    uint64_t busy_seen = 0;
    for (unsigned i = 0; i < 3; ++i) {
        assert(results[i].calls == 1 && results[i].status == WILL_WCP_OK);
        will_wcp_stats(nodes[i + 1].wcp, &stats);
        busy_seen += stats.busy_windows;
        assert(stats.fragment_retries == stats.retries);
    }
    assert(busy_seen && busy_seen <= busy_reports);
}

static void test_wide_loss(void) {
    wide = true;
    start_network(2);
    completion_t c = {0};
    drop_type = WILL_WCP_ECHO;
    drops = 1;
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, sizeof(sample),
                         NULL, done, &c, NULL) == WILL_WCP_OK);
    advance(35);
    will_wcp_stats_t stats;
    will_wcp_stats(nodes[1].wcp, &stats);
    assert(c.calls == 1 && c.status == WILL_WCP_OK && stats.fast_retries == 1);
    assert(stats.fragment_retries == 1 && stats.retries == 1 && !stats.busy_windows);
    assert(nodes[2].received == 1);
    c = (completion_t){0};
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 32, NULL,
                         done, &c, NULL) == WILL_WCP_OK);
    advance(30);
    will_wcp_node_status_t state;
    assert(will_wcp_node_status(nodes[1].wcp, 2, &state));
    assert(c.calls == 1 && state.rto_ms >= 20 && state.rto_ms < 60);
    uint8_t address[6];
    mac(address, 1);
    packet_t old = saved;
    assert(old.data[0] == WILL_WCP_SHORT);
    old.data[WILL_WCP_SHORT_HEADER] ^= 1;
    will_wcp_receive(nodes[2].wcp, address, old.data, old.length);
    will_wcp_stats(nodes[2].wcp, &stats);
    assert(stats.auth_failed == 1);
    will_wcp_destroy(nodes[2].wcp);
    nodes[2].wcp = NULL;
    advance(440);
    start_node(2, 2, false);
    advance(400);
    will_wcp_receive(nodes[2].wcp, address, saved.data, saved.length);
    will_wcp_stats(nodes[2].wcp, &stats);
    assert(stats.auth_failed == 1 && nodes[2].received == 2);
}

static void test_pair(void) {
    start_network(2);
    drop_type = WILL_WCP_ACK;
    duplicate_type = WILL_WCP_ECHO;
    drops = 2;
    completion_t c = {0};
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 50, NULL, done,
                         &c, NULL) == WILL_WCP_OK);
    advance(230);
    assert(c.calls == 1 && c.status == WILL_WCP_OK && nodes[2].received == 1);
    will_wcp_stats_t stats;
    will_wcp_stats(nodes[1].wcp, &stats);
    assert(stats.retries && stats.rtt_count == 1 && stats.rtt_p99_ms > 0);
    packet_t old = saved;
    will_wcp_destroy(nodes[2].wcp);
    nodes[2].wcp = NULL;
    advance(440);
    will_wcp_node_status_t state;
    assert(will_wcp_node_status(nodes[1].wcp, 2, &state) && !state.online);
    start_node(2, 2, false);
    advance(400);
    uint8_t address[6];
    mac(address, 1);
    will_wcp_receive(nodes[2].wcp, address, old.data, old.length);
    assert(nodes[2].received == 1);
    drop_forever = WILL_WCP_ECHO;
    c = (completion_t){0};
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 10, NULL, done,
                         &c, NULL) == WILL_WCP_OK);
    advance(800);
    assert(c.calls == 1 && c.status == WILL_WCP_TIMEOUT);
    drop_forever = 0;
    blocked = 1;
    uint32_t ticket;
    for (unsigned i = 0; i < 8; ++i)
        assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 1, NULL,
                             NULL, NULL, &ticket) == WILL_WCP_OK);
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 1, NULL, NULL,
                         NULL, NULL) == WILL_WCP_BUSY);
    assert(will_wcp_cancel(nodes[1].wcp, ticket));
    blocked = 0;
    advance(100);
    will_wcp_stats(nodes[1].wcp, &stats);
    assert(stats.queue_depth[1] == 0 && stats.queue_dropped[1] == 1);
}

static void test_fragment_timeout(bool lose_cancel, will_wcp_priority_t next) {
    start_network(2);
    completion_t first = {0}, second = {0};
    if (lose_cancel) {
        drop_type = WILL_WCP_CANCEL;
        drops = 1;
    }
    drop_forever = WILL_WCP_WINDOW;
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, sizeof(sample),
                         NULL, done, &first, NULL) == WILL_WCP_OK);
    advance(750);
    assert(first.calls == 1 && first.status == WILL_WCP_TIMEOUT && !drops);
    assert(nodes[2].received == 0);
    drop_forever = 0;
    /* A timed-out assembly must not block the next transfer on a healthy link.
     */
    const will_wcp_options_t options = {next, true, 0};
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, sizeof(sample),
                         &options, done, &second, NULL) == WILL_WCP_OK);
    advance(800);
    assert(second.calls == 1 && second.status == WILL_WCP_OK);
    assert(nodes[2].received == 1);
    will_wcp_stats_t stats;
    will_wcp_stats(nodes[2].wcp, &stats);
    assert(stats.reassembly_used == 0);
}

static void test_replay_order(void) {
    start_network(2);
    will_wcp_t *sender = nodes[1].wcp;
    const will_wcp_options_t first = {WILL_WCP_P0, true, 0};
    const will_wcp_options_t fast = {WILL_WCP_P1, false, 0};
    uint32_t ticket;
    completion_t fragmented = {0}, single = {0};
    drop_forever = WILL_WCP_WINDOW;
    drop_type = WILL_WCP_ACK;
    drops = 1;
    assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, sample, sizeof(sample),
                         &first, NULL, NULL, &ticket) == WILL_WCP_OK);
    /* This older ticket must wait for fragmentation capacity. A later
     * single frame gets the first P1 sequence, but loses its ACK. */
    assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, sample, 300, NULL, done,
                         &fragmented, NULL) == WILL_WCP_OK);
    assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, sample, 1, NULL, done,
                         &single, NULL) == WILL_WCP_OK);
    advance(10);
    assert(!drops && !single.calls && nodes[2].received == 1);
    for (unsigned i = 0; i < 63; ++i) {
        assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, sample, 1, &fast, NULL,
                             NULL, NULL) == WILL_WCP_OK);
        if (i % 6 == 5)
            advance(1);
    }
    advance(4);
    assert(nodes[2].received == 64);
    drop_forever = 0;
    assert(will_wcp_cancel(sender, ticket));
    advance(200);
    assert(single.calls == 1 && single.status == WILL_WCP_OK);
    assert(fragmented.calls == 1 && fragmented.status == WILL_WCP_OK);
    assert(nodes[2].received == 65);
}

static void test_mesh(unsigned total) {
    start_network(total);
    delay_fragment = 0;
    duplicate_type = WILL_WCP_ECHO;
    drop_type = WILL_WCP_ECHO;
    drop_src = 2;
    drops = 1;
    completion_t big = {0}, urgent = {0};
    will_wcp_options_t background = {.priority = WILL_WCP_P2, .reliable = true};
    will_wcp_options_t fast = {.priority = WILL_WCP_P0, .reliable = true};
    assert(will_wcp_send(nodes[2].wcp, total, WILL_WCP_ECHO, sample,
                         sizeof(sample), &background, done, &big,
                         NULL) == WILL_WCP_OK);
    assert(will_wcp_send(nodes[2].wcp, total, WILL_WCP_ECHO, sample, 6, &fast,
                         done, &urgent, NULL) == WILL_WCP_OK);
    for (unsigned i = 3; i <= total; ++i)
        assert(will_wcp_send(nodes[i].wcp, 1, WILL_WCP_ECHO, sample, 10, NULL,
                             NULL, NULL, NULL) == WILL_WCP_OK);
    advance(30);
    assert(urgent.calls == 1 && urgent.status == WILL_WCP_OK && !big.calls);
    advance(9000);
    assert(big.calls == 1 && big.status == WILL_WCP_OK &&
           nodes[total].received == 2);
    assert(nodes[1].received == total - 2);
    will_wcp_node_status_t ref;
    assert(will_wcp_node_status(nodes[total].wcp, 1, &ref) && ref.clock_valid &&
           ref.offset_ms < 0);
    will_wcp_stats_t stats;
    will_wcp_stats(nodes[total].wcp, &stats);
    assert(stats.reassembly_used == 0 && stats.reassembly_peak == 1 &&
           stats.duplicates);

    drop_type = 0;
    drop_src = 0;
    drop_forever = WILL_WCP_WINDOW;
    uint32_t ticket;
    completion_t cancelled = {0};
    assert(will_wcp_send(nodes[2].wcp, total, WILL_WCP_ECHO, sample,
                         sizeof(sample), &fast, done, &cancelled,
                         &ticket) == WILL_WCP_OK);
    advance(10);
    will_wcp_stats(nodes[total].wcp, &stats);
    assert(stats.reassembly_used == 1);
    assert(will_wcp_cancel(nodes[2].wcp, ticket));
    advance(20);
    will_wcp_stats(nodes[total].wcp, &stats);
    assert(stats.reassembly_used == 0 && cancelled.calls == 1 &&
           cancelled.status == WILL_WCP_CANCELLED);

    assert(will_wcp_send(nodes[2].wcp, total, WILL_WCP_ECHO, sample,
                         sizeof(sample), &fast, NULL, NULL,
                         &ticket) == WILL_WCP_OK);
    advance(10);
    will_wcp_stats(nodes[total].wcp, &stats);
    assert(stats.reassembly_used == 1);
    drop_forever = WILL_WCP_CANCEL;
    assert(will_wcp_cancel(nodes[2].wcp, ticket));
    advance(5000);
    will_wcp_stats(nodes[total].wcp, &stats);
    assert(stats.reassembly_used == 0 && stats.reassembly_expired == 1);
}

static will_wcp_rpc_result_t provider(void *ctx, will_wcp_type_t op,
                                      uint8_t peer, uint64_t object,
                                      uint32_t version, const uint8_t *input,
                                      size_t input_length, uint8_t *output,
                                      size_t capacity, size_t *output_length) {
    node_t *n = ctx;
    assert(peer == 1 && version == 3 && input_length && input[0] == 41);
    if (op == WILL_WCP_PAGE_REQ)
        assert(input_length == 8 && will_wcp_read_le(input + 4, 4) == 4096);
    else if (op == WILL_WCP_PAGE_COMMIT)
        assert(input_length == 6 && input[4] == 41);
    else if (op == WILL_WCP_CODE_REQ)
        assert(input_length == 4);
    else
        assert(input_length == 2);
    ++n->provider_calls;
    if (object != 99)
        return WILL_WCP_RPC_DENIED;
    *output_length =
        op == WILL_WCP_PAGE_REQ || op == WILL_WCP_CODE_REQ ? 4096 : 4;
    assert(capacity >= *output_length);
    memcpy(output, sample, *output_length);
    return WILL_WCP_RPC_OK;
}

typedef struct {
    unsigned calls;
    will_wcp_rpc_result_t result;
    size_t length;
} rpc_result_t;
static void rpc_done(will_wcp_rpc_result_t result, const uint8_t *data,
                     size_t length, void *ctx) {
    rpc_result_t *r = ctx;
    ++r->calls;
    r->result = result;
    r->length = length;
    if (length)
        assert(!memcmp(data, sample, length));
}

static void test_rpc(void) {
    start_network(2);
    will_wcp_providers_t providers = {
        .page = provider, .code = provider, .task = provider, .ctx = &nodes[2]};
    nodes[1].rpc = will_wcp_rpc_create(nodes[1].wcp, NULL);
    nodes[2].rpc = will_wcp_rpc_create(nodes[2].wcp, &providers);
    assert(nodes[1].rpc && nodes[2].rpc);
    advance(1);
    const will_wcp_type_t requests[] = {WILL_WCP_PAGE_REQ, WILL_WCP_CODE_REQ,
                                        WILL_WCP_PAGE_COMMIT,
                                        WILL_WCP_TASK_CREATE};
    const uint8_t input[] = {41, 0};
    for (unsigned i = 0; i < 4; ++i) {
        rpc_result_t result = {0};
        duplicate_type = requests[i];
        will_wcp_status_t status;
        if (requests[i] == WILL_WCP_PAGE_REQ)
            status = will_wdsm_wcp_read(nodes[1].rpc, 2, 99, 3, 41, 4096, 2000,
                                        rpc_done, &result);
        else if (requests[i] == WILL_WCP_CODE_REQ)
            status = will_wcode_wcp_fetch(nodes[1].rpc, 2, 99, 3, 41, 2000,
                                          rpc_done, &result);
        else if (requests[i] == WILL_WCP_PAGE_COMMIT)
            status =
                will_wdsm_wcp_commit(nodes[1].rpc, 2, 99, 3, 41, input,
                                     sizeof(input), 2000, rpc_done, &result);
        else
            status =
                will_dthread_wcp_create(nodes[1].rpc, 2, 99, 3, input,
                                        sizeof(input), 2000, rpc_done, &result);
        assert(status == WILL_WCP_OK);
        advance(900);
        assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
               result.length == (i < 2 ? 4096 : 4));
    }
    assert(nodes[2].provider_calls == 4);
    rpc_result_t result = {0};
    duplicate_type = 0;
    rpc_frames = 0;
    assert(will_wcp_rpc_request(nodes[1].rpc, 2, WILL_WCP_TASK_CREATE, 1, 3,
                                input, sizeof(input), 2000, rpc_done,
                                &result) == WILL_WCP_OK);
    advance(50);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_DENIED);
    assert(rpc_frames == (wide ? 3u : 4u));
    result = (rpc_result_t){0};
    drop_forever = WILL_WCP_TASK_RESULT;
    assert(will_wcp_rpc_request(nodes[1].rpc, 2, WILL_WCP_TASK_CREATE, 99, 3,
                                input, sizeof(input), 100, rpc_done,
                                &result) == WILL_WCP_OK);
    advance(200);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_TIMEOUT);
}

static void test_rpc_clock(bool late) {
    start_network(2);
    const will_wcp_providers_t providers = {.task = provider, .ctx = &nodes[2]};
    will_wcp_rpc_t *rpc = will_wcp_rpc_create(nodes[1].wcp, NULL);
    nodes[2].rpc = will_wcp_rpc_create(nodes[2].wcp, &providers);
    assert(rpc && nodes[2].rpc);
    const uint8_t input[] = {41, 0};
    rpc_result_t result = {0};
    /* A new service can submit before its first poll. Conversely, ESP-NOW
     * can dispatch a reply before the service gets to poll for timeouts. */
    if (late)
        will_wcp_rpc_poll(rpc, clock_ms(&nodes[1]));
    assert(will_wcp_rpc_request(rpc, 2, WILL_WCP_TASK_CREATE, 99, 3, input,
                                sizeof(input), late ? 5 : 100, rpc_done,
                                &result) == WILL_WCP_OK);
    if (late)
        advance(20);
    nodes[1].rpc = rpc;
    advance(150);
    assert(nodes[2].provider_calls == 1 && result.calls == 1);
    assert(result.result == (late ? WILL_WCP_RPC_TIMEOUT : WILL_WCP_RPC_OK));
    assert(result.length == (late ? 0u : 4u));
}

static void test_security(void) {
    size = 2;
    start_node(1, 1, false);
    start_node(2, 1, true);
    advance(550);
    will_wcp_node_status_t node;
    will_wcp_stats_t stats;
    assert(will_wcp_node_status(nodes[1].wcp, 2, &node) && !node.online);
    will_wcp_stats(nodes[1].wcp, &stats);
    assert(stats.auth_failed > 0);
    will_wcp_destroy(nodes[2].wcp);
    start_node(2, 2, false);
    advance(480);
    assert(will_wcp_node_status(nodes[1].wcp, 2, &node) && node.online);
    assert(will_wcp_send(nodes[1].wcp, 2, WILL_WCP_ECHO, sample, 8, NULL, NULL,
                         NULL, NULL) == WILL_WCP_OK);
    advance(150);
    assert(nodes[2].received == 1);
    uint8_t address[6];
    mac(address, 4);
    will_wcp_receive(nodes[2].wcp, address, saved.data, saved.length);
    mac(address, 1);
    saved.data[saved.length - 1] ^= 1;
    will_wcp_receive(nodes[2].wcp, address, saved.data, saved.length);
    will_wcp_stats(nodes[2].wcp, &stats);
    assert(nodes[2].received == 1 && stats.auth_failed >= 2);
}

static bool broadcast_test_handler(will_wcp_t *w, const will_wcp_message_t *m, void *ctx) {
    (void)w;
    assert(m->peer == 1 && m->type == WILL_WCP_P2P_TAKEN && m->length == 4);
    ++((node_t *)ctx)->received;
    return true;
}
static void test_broadcast_security(void) {
    size = 3;
    for (unsigned i = 1; i <= size; ++i) start_node(i, 1, false);
    assert(will_wcp_register(nodes[2].wcp, WILL_WCP_P2P_TAKEN, broadcast_test_handler, &nodes[2]));
    assert(will_wcp_register(nodes[3].wcp, WILL_WCP_P2P_TAKEN, broadcast_test_handler, &nodes[3]));
    advance(550);
    uint8_t payload[4] = {1, 2, 3, 4}, sender[6], wrong[6];
    mac(sender, 1); mac(wrong, 3);
    assert(will_wcp_broadcast(nodes[1].wcp, WILL_WCP_P2P_TAKEN, 11, payload, sizeof(payload)) == WILL_WCP_OK);
    packet_t original = saved_broadcast, altered = original;
    assert(original.length > 24);
    altered.data[24] ^= 1;
    will_wcp_receive(nodes[2].wcp, sender, altered.data, altered.length);
    will_wcp_receive(nodes[2].wcp, wrong, original.data, original.length);
    assert(!nodes[2].received);
    will_wcp_receive(nodes[2].wcp, sender, original.data, original.length);
    will_wcp_receive(nodes[2].wcp, sender, original.data, original.length);
    assert(nodes[2].received == 1);
    advance(20);
    assert(nodes[2].received == 1 && nodes[3].received == 1);
    assert(will_wcp_broadcast(nodes[1].wcp, WILL_WCP_P2P_TAKEN, 12, payload, sizeof(payload)) == WILL_WCP_OK);
    advance(20);
    will_wcp_receive(nodes[2].wcp, sender, original.data, original.length);
    assert(nodes[2].received == 2 && nodes[3].received == 2);
    will_wcp_stats_t stats; will_wcp_stats(nodes[2].wcp, &stats);
    assert(stats.auth_failed >= 2 && stats.duplicates >= 2);
    will_wcp_destroy(nodes[2].wcp);
    nodes[2].received = 0;
    start_node(2, 2, false);
    assert(will_wcp_register(nodes[2].wcp, WILL_WCP_P2P_TAKEN, broadcast_test_handler, &nodes[2]));
    advance(550);
    will_wcp_receive(nodes[2].wcp, sender, original.data, original.length);
    assert(!nodes[2].received);
    assert(will_wcp_broadcast(nodes[1].wcp, WILL_WCP_P2P_TAKEN, 13, payload, sizeof(payload)) == WILL_WCP_OK);
    advance(20);
    assert(nodes[2].received == 1 && nodes[3].received == 3);
}
static void test_peer_serial_order(void) {
    assert(will_peer_serial_order(65535, 65536) == 1);
    assert(will_peer_serial_order(65536, 65536) == 0);
    assert(will_peer_serial_order(65536, 65535) == -1);
    assert(will_peer_serial_order(4, 4 + 32767) == 1);
    assert(will_peer_serial_order(4, 4 + 32768) == -2);
    assert(will_peer_serial_order(4, 4 + 65536) == -2);
    assert(will_peer_serial_order(UINT32_MAX, 0) == -1);
}
#ifdef CONFIG_WILL_CLUSTER_NINE
static bool broadcast_capacity_handler(will_wcp_t *w, const will_wcp_message_t *m, void *ctx) {
    (void)w;
    assert(m->peer == 1 && m->type == WILL_WCP_PAGE_LEASE && m->length == 60);
    ++((node_t *)ctx)->received;
    return true;
}
static void test_broadcast_capacity(void) {
    size = 9;
    for (unsigned i = 1; i <= size; ++i) start_node(i, 1, false);
    for (unsigned i = 2; i <= size; ++i)
        assert(will_wcp_register(nodes[i].wcp, WILL_WCP_PAGE_LEASE, broadcast_capacity_handler, &nodes[i]));
    advance(550);
    uint8_t payload[60] = {0};
    assert(will_wcp_broadcast(nodes[1].wcp, WILL_WCP_PAGE_LEASE, 42, payload, sizeof(payload)) == WILL_WCP_OK);
    assert(saved_broadcast.length <= 250);
    advance(20);
    for (unsigned i = 2; i <= size; ++i) assert(nodes[i].received == 1);
    printf("broadcast nine bytes=%zu recipients=8 payload=60\n", saved_broadcast.length);
}
#endif

static void test_board(unsigned total, bool bad_key) {
    board_mode = true;
    size = total;
    for (unsigned id = 1; id <= size; ++id)
        start_node(id, 1, bad_key && id == size);
    advance(bad_key ? 31000 : 24000);
    for (unsigned id = 1; id <= size; ++id)
        assert(board_tests[id].done && (board_tests[id].passed == !bad_key));
}

static uint8_t directory[WILL_TXN_STORE_SIZE];
static bool fail_write;
static bool load_directory(void *ctx, uint8_t *data, size_t length) {
    (void)ctx;
    assert(length == sizeof(directory));
    memcpy(data, directory, length);
    return true;
}
static bool save_directory(void *ctx, const uint8_t *data, size_t length) {
    (void)ctx;
    if (fail_write)
        return false;
    assert(length == sizeof(directory));
    memcpy(directory, data, length);
    return true;
}
static void cluster_node(uint8_t id, uint64_t epoch) {
    will_wdsm_memory_destroy(nodes[id].memory);
    nodes[id].memory = NULL;
    will_gaddr_destroy(nodes[id].addresses);
    nodes[id].addresses = NULL;
    will_txn_destroy(nodes[id].txn);
    will_wcp_destroy(nodes[id].wcp);
    start_node(id, epoch, false);
    will_txn_config_t config = {.master = master,
                                .roster = (1u << size) - 1,
                                .load = load_directory,
                                .save = save_directory};
    nodes[id].txn = will_txn_create(nodes[id].wcp, &config);
    assert(nodes[id].txn);
}
static void check_cluster(uint8_t owner, uint32_t generation) {
    const will_member_view_t *view = will_txn_view(nodes[master].txn);
    for (uint8_t id = 1; id <= size; ++id) {
        will_txn_t *txn = nodes[id].txn;
        assert(will_txn_ready(txn));
        assert(will_txn_view(txn)->version == view->version);
        assert(!memcmp(will_txn_view(txn)->epoch, view->epoch,
                       sizeof(view->epoch)));
        will_resource_t entry;
        assert(will_txn_get(txn, 3, &entry));
        assert(entry.owner == owner && entry.generation == generation);
    }
}
static void test_cluster(unsigned total) {
    size = total;
    master = 2;
    for (uint8_t id = 1; id <= size; ++id)
        cluster_node(id, 1);
    advance(750);
    check_cluster(0, 0);
    will_txn_t *leader = nodes[master].txn;
    assert(will_txn_begin(nodes[1].txn, 3, 1, 0, 100) == WILL_WCP_REJECTED);
    duplicate_type = WILL_WCP_PREPARE;
    uint64_t start = now;
    assert(will_txn_begin(leader, 3, 1, 0, 100) == WILL_WCP_OK);
    assert(will_txn_begin(leader, 3, 3, 0, 100) == WILL_WCP_BUSY);
    while (!will_txn_ready(leader) && now - start < 100)
        advance(1);
    printf("cluster,%u,simulated_ms,%llu\n", size,
           (unsigned long long)(now - start));
    assert(now - start < 45 && will_txn_state(leader) == WILL_TXN_COMMITTED);
    check_cluster(1, 1);
    duplicate_type = 0;
    assert(will_txn_begin(leader, 3, 0, 0, 100) == WILL_WCP_REJECTED);
    assert(will_txn_begin(leader, 3, 0, 1, 100) == WILL_WCP_OK);
    advance(5);
    assert(will_txn_abort(leader));
    advance(100);
    check_cluster(1, 1);
    drop_forever = WILL_WCP_VOTE;
    drop_src = 3;
    assert(will_txn_begin(leader, 3, 0, 1, 60) == WILL_WCP_OK);
    advance(110);
    assert(will_txn_state(leader) == WILL_TXN_ABORTED);
    check_cluster(1, 1);
    drop_forever = drop_src = 0;
    fail_write = true;
    assert(will_txn_begin(leader, 3, 0, 1, 100) == WILL_WCP_OK);
    advance(100);
    fail_write = false;
    check_cluster(1, 1);
    drop_forever = WILL_WCP_COMMIT;
    assert(will_txn_begin(leader, 3, 0, 1, 100) == WILL_WCP_OK);
    advance(30);
    will_resource_t pending;
    assert(!will_txn_get(nodes[1].txn, 3, &pending));
    advance(1270);
    check_cluster(0, 2);
    drop_forever = 0;
    uint32_t version = will_txn_view(leader)->version;
    isolated = 3;
    advance(600);
    assert(!will_txn_ready(nodes[3].txn));
    assert(will_txn_view(leader)->version == version);
    assert(will_txn_begin(leader, 3, 1, 2, 100) == WILL_WCP_OFFLINE);
    isolated = 0;
    advance(850);
    check_cluster(0, 2);
    assert(will_txn_begin(leader, 3, 3, 2, 100) == WILL_WCP_OK);
    advance(3);
    cluster_node(3, 2);
    advance(1200);
    assert(will_txn_view(leader)->version > version);
    check_cluster(0, 2);
    uint8_t stale[18] = {0};
    will_wcp_write_le(stale, version, 4);
    will_wcp_write_le(stale + 4, 2, 4);
    stale[8] = 3;
    stale[9] = 1;
    will_wcp_options_t options = {
        .priority = WILL_WCP_P0, .reliable = true, .transaction = 999};
    completion_t rejected = {0};
    assert(will_wcp_send(nodes[master].wcp, 1, WILL_WCP_PREPARE, stale,
                         sizeof(stale), &options, done, &rejected,
                         NULL) == WILL_WCP_OK);
    advance(60);
    assert(rejected.status == WILL_WCP_REJECTED);
    assert(will_txn_begin(leader, 3, 3, 2, 100) == WILL_WCP_OK);
    advance(100);
    check_cluster(3, 3);
    assert(will_txn_begin(leader, 3, 0, 3, 100) == WILL_WCP_OK);
    advance(5);
    cluster_node(master, 2);
    advance(1300);
    check_cluster(3, 3);
}

typedef struct {
    unsigned calls;
    will_status_t status;
} address_result_t;

static void address_done(will_status_t result, will_page_id_t page, void *ctx) {
    address_result_t *report = ctx;
    assert(page == 3);
    ++report->calls;
    report->status = result;
}

static void address_node(uint8_t id, uint64_t epoch) {
    cluster_node(id, epoch);
    nodes[id].addresses =
        will_gaddr_create(nodes[id].wcp, nodes[id].txn, 0x10000000, 4096);
    assert(nodes[id].addresses);
}

static void test_addresses(void) {
    master = 2;
    size = 3;
    for (uint8_t id = 1; id <= size; ++id)
        address_node(id, 1);
    will_gaddr_space_t *first = nodes[1].addresses,
                       *second = nodes[3].addresses;
    will_page_id_t page;
    uint32_t offset;
    will_gaddr_t address;
    assert(will_gaddr_page_base(first, 15, &address) && address == 0x1000f000);
    assert(will_gaddr_locate(first, address + 4095, &page, &offset) &&
           page == 15 && offset == 4095);
    assert(will_gaddr_locate(first, address + 4096, &page, &offset) && page == 16 && !offset);
    assert(will_gaddr_page_base(first, WILL_TXN_RESOURCES - 1, &address));
    assert(!will_gaddr_locate(first, address + 4096, &page, &offset));
    assert(!will_gaddr_locate(first, 0x0fffffff, &page, &offset));
    assert(!will_gaddr_page_base(first, WILL_TXN_RESOURCES, &address));
    advance(750);
    will_page_entry_t initial, current;
    assert(will_gaddr_query(first, 3, &initial) == WILL_OK);
    assert(initial.state == WILL_PAGE_FREE && initial.generation == 0);
    address_result_t a = {0}, b = {0};
    duplicate_type = WILL_WCP_ADDR_REQ;
    assert(will_gaddr_request(first, 3, true, &initial, 300, address_done,
                              &a) == WILL_OK);
    assert(will_gaddr_request(second, 3, true, &initial, 300, address_done,
                              &b) == WILL_OK);
    advance(6);
    assert(will_gaddr_query(nodes[master].addresses, 3, &current) == WILL_OK);
    assert(current.state == WILL_PAGE_RESERVED && current.generation == 0);
    will_page_bitmap_t free_pages;
    assert(will_gaddr_free_bitmap(nodes[master].addresses, &free_pages) ==
           WILL_OK);
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; ++i)
        assert(will_page_bitmap_test(&free_pages, i) == (i != 3));
    advance(400);
    duplicate_type = 0;
    assert(a.calls == 1 && b.calls == 1 &&
           (a.status == WILL_OK) != (b.status == WILL_OK));
    const uint8_t owner = a.status == WILL_OK ? 1 : 3;
    check_cluster(owner, 1);

    // Replay the accepted service request with a new WCP sequence.
    uint8_t replay[20] = {0};
    will_wcp_write_le(replay, initial.view, 4);
    will_wcp_write_le(replay + 8, 300, 2);
    replay[10] = 3;
    replay[11] = 1;
    will_wcp_options_t options = {WILL_WCP_P0, true, 1};
    assert(will_wcp_send(nodes[owner].wcp, master, WILL_WCP_ADDR_REQ, replay,
                         sizeof(replay), &options, NULL, NULL,
                         NULL) == WILL_WCP_OK);
    advance(120);
    check_cluster(owner, 1);
    assert(a.calls == 1 && b.calls == 1);
    assert(will_gaddr_query(first, 3, &current) == WILL_OK);
    const uint8_t other = owner == 1 ? 3 : 1;
    assert(will_gaddr_request(nodes[other].addresses, 3, false, &current, 300,
                              address_done, &b) == WILL_ERR_REJECTED);
    assert(will_gaddr_request(nodes[owner].addresses, 3, false, &initial, 300,
                              address_done, &a) == WILL_ERR_STALE);

    // Leave the page allocated when one worker never votes.
    a = (address_result_t){0};
    drop_forever = WILL_WCP_VOTE;
    drop_src = other;
    assert(will_gaddr_request(nodes[owner].addresses, 3, false, &current, 60,
                              address_done, &a) == WILL_OK);
    advance(200);
    assert(a.calls == 1 &&
           (a.status == WILL_ERR_TIMEOUT || a.status == WILL_ERR_REJECTED));
    check_cluster(owner, 1);
    drop_forever = drop_src = 0;

    // An old view cannot release the page even when the generation agrees.
    address_node(other, 2);
    advance(900);
    check_cluster(owner, 1);
    assert(will_gaddr_request(nodes[owner].addresses, 3, false, &current, 300,
                              address_done, &a) == WILL_ERR_STALE);
    assert(will_gaddr_query(nodes[owner].addresses, 3, &current) == WILL_OK);
    a = (address_result_t){0};
    assert(will_gaddr_request(nodes[owner].addresses, 3, false, &current, 300,
                              address_done, &a) == WILL_OK);
    advance(300);
    assert(a.calls == 1 && a.status == WILL_OK);
    check_cluster(0, 2);
    assert(will_gaddr_free_bitmap(nodes[master].addresses, &free_pages) == WILL_OK);
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; ++i)
        assert(will_page_bitmap_test(&free_pages, i));
}

static void memory_done(will_status_t status, void *ctx) {
    address_result_t *report = ctx;
    ++report->calls;
    report->status = status;
}

static void start_memory(void) {
    master = 2;
    size = 4;
    for (uint8_t id = 1; id <= size; ++id) {
        cluster_node(id, 1);
        node_t *node = &nodes[id];
        node->addresses = will_gaddr_create(node->wcp, node->txn, 0, 4096);
        node->memory =
            will_wdsm_memory_create(node->wcp, node->txn, node->addresses);
        assert(node->memory);
    }
    advance(750);
    will_page_entry_t entry;
    assert(will_gaddr_query(nodes[3].addresses, 3, &entry) == WILL_OK);
    address_result_t claim = {0};
    assert(will_gaddr_request(nodes[3].addresses, 3, true, &entry, 300,
                              address_done, &claim) == WILL_OK);
    advance(200);
    assert(claim.calls == 1 && claim.status == WILL_OK);
    check_cluster(3, 1);
}

static void managed_done(will_status_t status, will_page_id_t page, void *ctx) {
    assert(page == 0);
    memory_done(status, ctx);
}
static void node_two_done(will_status_t status, will_page_id_t page, void *ctx) {
    assert(page == 32);
    memory_done(status, ctx);
}
static void managed_node(uint8_t id, uint64_t epoch) {
    cluster_node(id, epoch);
    node_t *node = &nodes[id];
    node->addresses =
        will_gaddr_create(node->wcp, node->txn, 0x10000000, managed_page);
    node->memory =
        will_wdsm_memory_create(node->wcp, node->txn, node->addresses);
    assert(node->memory);
}

static void check_object(will_mem_ref_t ref, unsigned owner, unsigned version,
                         const uint8_t *expected, unsigned length) {
    uint8_t copy[8192];
    for (unsigned id = 1; id <= size; id++) {
        will_page_entry_t e;
        assert(will_gaddr_query(nodes[id].addresses, 0, &e) == WILL_OK);
        assert(e.owner == owner && e.generation == ref.generation &&
               e.ownership == version && e.bytes == length &&
               e.state == WILL_PAGE_OWNED);
        will_status_t status =
            will_mem_read(nodes[id].memory, ref, 0, copy, length);
        if (id == owner)
            assert(status == WILL_OK && !memcmp(copy, expected, length));
        else {
            assert(status == WILL_ERR_REJECTED);
            assert(will_mem_write(nodes[id].memory, ref, 0, expected, 1) ==
                   WILL_ERR_REJECTED);
        }
    }
}

static atomic_int pin_stage;
static void pin_body(void *data, uint32_t bytes, void *ctx) {
    (void)ctx;
    assert(bytes == 4096);
    *(uint8_t *)data = 97;
    pin_stage = 1;
    while (pin_stage == 1)
        sched_yield();
}
static void *pin_thread(void *arg) {
    assert(will_vmem_run_pinned(nodes[1].memory, *(will_mem_ref_t *)arg, 2000, pin_body,
                                NULL) == WILL_OK);
    pin_stage = 3;
    return NULL;
}

static void test_v2(const char *name) {
    master = 2;
    wide = true;
    size = !strcmp(name, "v2_frames") ? 8 : 3;
    managed_page = 262144;
    for (unsigned i = 1; i <= size; ++i)
        managed_node(i, 1);
    advance(900);
    node_t *a = &nodes[1], *b = &nodes[3];
    will_wcp_peer_limits_t limits;
    assert(will_wcp_peer_limits(a->wcp, 3, &limits));
    assert(limits.single_payload == 1442 && limits.payload_stride == 1438);
    if (!strcmp(name, "v2_bounds")) {
        const unsigned sizes[] = {1441, 1442, 1443, 2876, 2877, 8192};
        unsigned previous = b->received;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
            completion_t c = {0};
            max_bytes = 0;
            assert(will_wcp_send(a->wcp, 3, WILL_WCP_ECHO, sample, sizes[i], NULL, done, &c,
                                 NULL) == WILL_WCP_OK);
            advance(100);
            assert(c.calls == 1 && c.status == WILL_WCP_OK);
            assert(b->received == previous + i + 1);
            assert(max_bytes == (i ? 1470 : 1469));
        }
        return;
    }
    if (!strcmp(name, "v2_handles")) {
        will_wcp_reservation_t old, current;
        uint8_t *data;
        assert(will_wcp_tx_reserve(a->wcp, 3, WILL_WCP_ECHO, 8192, NULL, 0, &old, &data) ==
               WILL_WCP_OK);
        will_wcp_tx_release(old);
        will_wcp_tx_release(old);
        assert(will_wcp_tx_reserve(a->wcp, 3, WILL_WCP_ECHO, 8192, NULL, 0, &current, &data) ==
               WILL_WCP_OK);
        will_wcp_tx_release(old);
        assert(will_wcp_tx_submit(old, NULL, NULL, NULL) == WILL_WCP_INVALID);
        isolated = 3;
        advance(1100);
        assert(!will_wcp_peer_limits(a->wcp, 3, &limits));
        assert(will_wcp_tx_submit(current, NULL, NULL, NULL) == WILL_WCP_INVALID);
        will_wcp_tx_release(current);
        return;
    }
    if (!strcmp(name, "v2_pool")) {
        will_wcp_reservation_t handles[4];
        uint8_t *data;
        will_wcp_options_t opt = {WILL_WCP_P2, true, 12};
        for (int i = 0; i < 3; i++)
            assert(will_wcp_tx_reserve(a->wcp, 3, WILL_WCP_ECHO, 8192, &opt, now + 50,
                                       &handles[i], &data) == WILL_WCP_OK);
        assert(will_wcp_tx_reserve(a->wcp, 3, WILL_WCP_ECHO, 8192, &opt, 0, &handles[3],
                                   &data) == WILL_WCP_BUSY);
        opt.priority = WILL_WCP_P0;
        assert(will_wcp_tx_reserve(a->wcp, 3, WILL_WCP_ECHO, 1442, &opt, 0, &handles[3],
                                   &data) == WILL_WCP_OK);
        memcpy(data, sample, 1442);
        assert(will_wcp_tx_submit(handles[3], NULL, NULL, NULL) == WILL_WCP_OK);
        will_wcp_tx_release(handles[3]);
        advance(60);
        assert(max_bytes == 1470);
        assert(will_wcp_tx_submit(handles[1], NULL, NULL, NULL) == WILL_WCP_INVALID);
        will_wcp_tx_release(handles[1]);
        return;
    }
    bool sync_error = !strcmp(name, "v2_sync");
    bool poison = !strcmp(name, "v2_poison");
    if (sync_error || poison)
        assert(will_mem_enable_window(poison ? a->memory : b->memory));
    unsigned n = 4096;
    if (!strcmp(name, "v2_big"))
        n = 262144;
    if (!strcmp(name, "v2_medium"))
        n = 65536;
    if (!strcmp(name, "v2_tail"))
        n = 8192;
    if (!strcmp(name, "v2_full"))
        n = 8172;
    static uint8_t source[262144], target[262144];
    for (unsigned i = 0; i < n; ++i)
        source[i] = i * 7 + 21;
    will_mem_ref_t ref;
    address_result_t result = {0};
    assert(will_mem_alloc(a->memory, n, &ref, 2000, managed_done, &result) == WILL_OK);
    advance(300);
    assert(result.calls == 1 && result.status == WILL_OK);
    assert(will_mem_write(a->memory, ref, 0, source, n) == WILL_OK);
    result = (address_result_t){0};
    traffic = data_frames = 0;
    if (!strcmp(name, "v2_fetch_race")) {
        drop_forever = WILL_WCP_MOVE_READY;
        assert(will_mem_acquire(b->memory, ref, 2000, managed_done, &result) == WILL_OK);
        advance(100);
        address_result_t read = {0};
        target[0] = 0xab;
        will_status_t rc =
            will_mem_fetch(nodes[2].memory, ref, 0, target, 4, 500, memory_done, &read);
        if (rc == WILL_OK) {
            advance(100);
            assert(read.calls == 1 && read.status != WILL_OK);
        } else {
            assert(rc == WILL_ERR_BUSY || rc == WILL_ERR_STALE);
        }
        assert(target[0] == 0xab);
        drop_forever = 0;
        advance(2000);
        assert(result.calls == 1);
        return;
    }
    if (!strcmp(name, "v2_fetch")) {
        assert(will_mem_fetch(b->memory, ref, 8, target, 4, 500, memory_done, &result) ==
               WILL_OK);
        advance(50);
        assert(result.calls == 1 && result.status == WILL_OK && !memcmp(source + 8, target, 4));
        assert(traffic == 3);
        assert(will_mem_fetch(b->memory, ref, 0, target, n, 500, memory_done, &result) ==
               WILL_OK);
        advance(100);
        assert(result.calls == 2 && !memcmp(source, target, n));
        check_object(ref, 1, 1, source, n);
        drop_forever = WILL_WCP_MEM_FETCH_RESULT;
        target[0] = 0;
        assert(will_mem_fetch(b->memory, ref, 0, target, 4, 30, memory_done, &result) ==
               WILL_OK);
        advance(100);
        assert(result.calls == 3 && result.status == WILL_ERR_TIMEOUT && !target[0]);
        return;
    }
    if (!strcmp(name, "v2_pin")) {
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, pin_thread, &ref));
        while (!pin_stage) {
            advance(1);
            sched_yield();
        }
        assert(will_mem_free(a->memory, ref, 500, managed_done, &result) == WILL_OK);
        advance(100);
        assert(result.calls == 1 && result.status != WILL_OK);
        assert(will_mem_acquire(b->memory, ref, 500, managed_done, &result) == WILL_OK);
        advance(100);
        assert(result.calls == 2 && result.status != WILL_OK);
        pin_stage = 2;
        while (pin_stage != 3) {
            advance(1);
            sched_yield();
        }
        assert(!pthread_join(thread, NULL));
        source[0] = 97;
        check_object(ref, 1, 1, source, n);
        return;
    }
    if (!strcmp(name, "v2_offline")) {
        assert(will_mem_acquire(nodes[2].memory, ref, 2000, managed_done, &result) == WILL_OK);
        advance(300);
        isolated = 3;
        advance(900);
        assert(will_mem_read(nodes[2].memory, ref, 0, target, n) == WILL_OK);
        assert(!memcmp(source, target, n));
        assert(will_mem_write(nodes[2].memory, ref, 0, source, n) == WILL_ERR_OFFLINE);
        return;
    }
    if (!strcmp(name, "v2_first"))
        missing_fragment = 0;
    if (!strcmp(name, "v2_middle"))
        missing_fragment = 1;
    if (!strcmp(name, "v2_last"))
        missing_fragment = 2;
    bool lost = missing_fragment >= 0;
    bool queue = !strcmp(name, "v2_queue") || !strcmp(name, "v2_expiry");
    hide_commit = !strcmp(name, "v2_early");
    capture_batch = !strcmp(name, "v2_duplicate") || !strcmp(name, "v2_corrupt");
    if (capture_batch)
        drop_forever = WILL_WCP_MOVE_READY;
    fail_sync = sync_error || poison;
    fail_reopen = poison;
    assert(will_mem_acquire(b->memory, ref, 10000, managed_done, &result) == WILL_OK);
    if (queue) {
        bool expire = !strcmp(name, "v2_expiry");
        advance(12);
        address_result_t another = {0};
        will_page_entry_t entry;
        assert(will_gaddr_query(a->addresses, 3, &entry) == WILL_OK);
        assert(will_gaddr_request(a->addresses, 3, true, &entry, expire ? 5 : 1000,
                                  address_done, &another) == WILL_OK);
        advance(300);
        assert(result.calls == 1 && result.status == WILL_OK);
        assert(another.calls == 1 && another.status == (expire ? WILL_ERR_TIMEOUT : WILL_OK));
        assert(will_gaddr_query(a->addresses, 3, &entry) == WILL_OK);
        assert(entry.owner == (expire ? 0 : 1));
        return;
    }
    if (capture_batch) {
        advance(40);
        assert(batch_id && !result.calls);
        will_wcp_options_t options = {WILL_WCP_P1, true, batch_id};
        bool corrupt = !strcmp(name, "v2_corrupt");
        memcpy(target, source, n);
        if (corrupt)
            target[9] ^= 1;
        assert(will_wcp_send_prefixed(a->wcp, 3, WILL_WCP_MOVE_DATA, batch_prefix,
                                      sizeof(batch_prefix), target, n, &options, NULL, NULL,
                                      NULL) == WILL_WCP_OK);
        advance(25);
        drop_forever = 0;
        advance(400);
        if (corrupt) {
            assert(failure_messages && result.calls == 1 && result.status != WILL_OK);
            check_object(ref, 1, 1, source, n);
        } else {
            will_wdsm_stats_t s;
            will_wdsm_stats(b->memory, &s);
            assert(s.duplicate_batches == 1 && result.calls == 1 && result.status == WILL_OK);
            check_object(ref, 3, 2, source, n);
        }
        return;
    }
    if (sync_error || poison) {
        advance(200);
        assert(!fail_sync && !fail_reopen && result.calls == 1 && result.status != WILL_OK);
        if (sync_error) {
            assert(failure_messages);
            check_object(ref, 1, 1, source, n);
        } else {
            assert(will_mem_read(a->memory, ref, 0, target, 1) == WILL_ERR_NOT_FOUND);
            assert(will_mem_write(a->memory, ref, 0, target, 1) == WILL_ERR_NOT_FOUND);
        }
        return;
    }
    for (unsigned i = 0; !result.calls && i < 10000; i++)
        advance(1);
    advance(30);
    assert(result.calls == 1 && result.status == WILL_OK);
    assert(will_mem_read(b->memory, ref, 0, target, n) == WILL_OK &&
           !memcmp(source, target, n));
    will_wdsm_stats_t stats;
    will_wdsm_stats(a->memory, &stats);
    assert(stats.migration_batches == (n + 8171) / 8172);
    if (lost)
        assert(missing_fragment == -1 && data_frames == 4);
    if (hide_commit) {
        assert(!will_txn_ready(nodes[master].txn));
        assert(will_mem_read(a->memory, ref, 0, target, 1) == WILL_ERR_BUSY);
        hide_commit = false;
        advance(500);
        assert(result.calls == 1);
        check_object(ref, 3, 2, source, n);
    }
    if (n == 8192)
        assert(data_frames == 6);
    if (size == 8) {
        printf("traffic=%u data=%u\n", traffic, data_frames);
        assert(data_frames == 3 && traffic - data_frames - 1 <= 41);
    }
}

static void test_private_heap(void) {
    uint8_t *slots[WILL_LOCAL_SLOTS];
    assert(!will_local_alloc(0) &&
           !will_local_alloc(WILL_LOCAL_SLOT_BYTES + 1));
    for (unsigned i = 0; i < WILL_LOCAL_SLOTS; i++) {
        slots[i] = will_local_alloc(WILL_LOCAL_SLOT_BYTES);
        assert(slots[i] &&
               will_local_contains(slots[i] + WILL_LOCAL_SLOT_BYTES - 1));
        slots[i][0] = i + 1;
    }
    assert(!will_local_alloc(1) && !will_local_free(slots[0] + 1));
    assert(!will_local_contains(&slots) && !will_local_free(&slots));
    master = 1;
    size = 2;
    cluster_node(1, 1);
    uintptr_t base = (uintptr_t)slots[0] & ~(uintptr_t)4095;
    assert(!will_gaddr_create(nodes[1].wcp, nodes[1].txn, base, 4096));
    for (unsigned i = 0; i < WILL_LOCAL_SLOTS; i++) {
        assert(slots[i][0] == i + 1);
        assert(will_local_free(slots[i]) && !will_local_free(slots[i]));
    }
    uint8_t *again = will_local_alloc(1);
    assert(again && !*again && will_local_free(again) && !count);
}

/* Linux-only hardware experiment. A single application thread faults.
 * The handler uses async-signal-safe pipes only. No WCP in signal context. */
static int faults[2], wakeup[2];
static void fault_handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    uintptr_t fault = (uintptr_t)info->si_addr;
    char ok;
    if (sig != SIGSEGV || info->si_code != SEGV_ACCERR || fault < 0x10000000 ||
        fault >= 0x10001000 ||
        write(faults[1], &fault, sizeof(fault)) != sizeof(fault) ||
        read(wakeup[0], &ok, 1) != 1 || !ok)
        _exit(100);
}
static void *application(void *arg) {
    volatile int *p = arg;
    *p += 10;
    return NULL;
}
static void visit_int(will_status_t status, void *ptr, uint32_t bytes,
                      void *ctx) {
    assert(status == WILL_OK && ptr && bytes == 4096);
    assert(!will_local_contains(ptr));
    *(int *)ptr += 10;
    ++*(unsigned *)ctx;
}
static void neighbor_done(will_status_t status, will_page_id_t page,
                          void *ctx) {
    assert(page == 1);
    memory_done(status, ctx);
}
static void test_group(void) {
    managed_page = 4 * 65536;
    master = 2;
    size = 3;
    for (unsigned i = 1; i <= size; i++)
        managed_node(i, 1);
    will_wdsm_memory_t *a = nodes[1].memory, *b = nodes[3].memory;
    assert(will_mem_enable_window(b));
    advance(900);
    will_mem_ref_t ref, neighbor;
    address_result_t r = {0};
    assert(will_mem_alloc(a, managed_page, &ref, 30000, managed_done, &r) ==
           WILL_OK);
    advance(300);
    assert(r.calls == 1 && r.status == WILL_OK);
    assert(will_mem_alloc(b, 4, &neighbor, 30000, neighbor_done, &r) ==
           WILL_OK);
    advance(300);
    assert(r.calls == 2 && r.status == WILL_OK &&
           neighbor.address == ref.address + managed_page);
    volatile unsigned *guard = (void *)(uintptr_t)neighbor.address;
    *guard = 123;
    static uint8_t expected[4 * 65536], received[4 * 65536];
    for (unsigned i = 0; i < managed_page; i++)
        expected[i] = (i * 13) ^ (i >> 16);
    assert(will_mem_write(a, ref, 0, expected, managed_page) == WILL_OK);
    assert(will_vmem_resolve(b, ref, neighbor.address, 30000, managed_done,
                             &r) == WILL_ERR_INVALID);
    assert(will_vmem_resolve(b, ref, neighbor.address - 1, 30000, managed_done,
                             &r) == WILL_OK);
    for (int i = 0; i < 300 && r.calls < 3; i++) {
        advance(100);
        assert(*guard == 123);
    }
    assert(r.calls == 3 && r.status == WILL_OK);
    uint8_t *data = (void *)(uintptr_t)ref.address;
    assert(!memcmp(data, expected, managed_page));
    for (unsigned i = 0; i < 4; i++) {
        expected[i * 65536] = data[i * 65536] = 77 + i;
        expected[i * 65536 + 65535] = data[i * 65536 + 65535] = 88 + i;
    }
    assert(will_mem_acquire(a, ref, 30000, managed_done, &r) == WILL_OK);
    for (int i = 0; i < 300 && r.calls < 4; i++) {
        advance(100);
        assert(*guard == 123);
    }
    assert(r.calls == 4 && r.status == WILL_OK);
    assert(will_mem_read(a, ref, 0, received, managed_page) == WILL_OK &&
           !memcmp(expected, received, managed_page));
    assert(will_mem_free(a, ref, 30000, managed_done, &r) == WILL_OK);
    advance(300);
    will_mem_ref_t fresh;
    assert(will_mem_alloc(b, managed_page, &fresh, 30000, managed_done, &r) ==
           WILL_OK);
    advance(300);
    assert(r.calls == 6 && r.status == WILL_OK &&
           fresh.address == ref.address && fresh.generation != ref.generation);
    assert(will_vmem_resolve(b, ref, ref.address, 30000, managed_done, &r) ==
           WILL_ERR_STALE);
    memset(expected, 0, managed_page);
    assert(!memcmp(data, expected, managed_page) && *guard == 123);
}
static void test_vmem(const char *name) {
    if (!strcmp(name, "vmem_group")) {
        test_group();
        return;
    }
    master = 2;
    size = 3;
    for (unsigned i = 1; i <= size; i++)
        managed_node(i, 1);
    will_wdsm_memory_t *a = nodes[1].memory, *b = nodes[3].memory;
    bool scoped = !strcmp(name, "vmem_scoped");
    if (!scoped) {
        assert(will_mem_enable_window(b) && will_mem_faultable(b));
        assert(
            !will_mem_enable_window(a)); /* Never overwrite a prior mapping. */
    }
    assert(!will_mem_faultable(a));
    advance(900);
    int *private_value = will_local_alloc(sizeof(int));
    assert(private_value);
    *private_value = 17;
    will_mem_ref_t ref;
    address_result_t result = {0};
    assert(will_mem_alloc(a, 4096, &ref, 1500, managed_done, &result) ==
           WILL_OK);
    advance(250);
    int initial = 42;
    assert(result.calls == 1 && result.status == WILL_OK);
    assert(will_mem_write(a, ref, 0, &initial, sizeof(initial)) == WILL_OK);
    unsigned visits = 0;
    volatile int *p = (volatile int *)(uintptr_t)ref.address;
    assert(will_vmem_resolve(a, ref, ref.address, 100, managed_done, &result) ==
           WILL_ERR_UNSUPPORTED);
    if (!scoped) {
        assert(will_vmem_resolve(b, ref, (uintptr_t)private_value, 100,
                                 managed_done, &result) == WILL_ERR_INVALID);
        assert(will_vmem_resolve(b, ref, (uintptr_t)&initial, 100, managed_done,
                                 &result) == WILL_ERR_INVALID);
        assert(will_vmem_resolve(b, ref, ref.address + 4096, 100, managed_done,
                                 &result) == WILL_ERR_INVALID);
    }
    if (!strcmp(name, "vmem_fault")) {
        assert(pipe(faults) == 0 && pipe(wakeup) == 0);
        struct sigaction previous,
            sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO};
        sigemptyset(&sa.sa_mask);
        assert(!sigaction(SIGSEGV, &sa, &previous));
        for (unsigned i = 0; i < 2; i++) {
            pthread_t app;
            assert(!pthread_create(&app, NULL, application, (void *)p));
            uintptr_t addr;
            assert(read(faults[0], &addr, sizeof(addr)) == sizeof(addr) &&
                   addr == ref.address);
            result = (address_result_t){0};
            assert(will_vmem_resolve(b, ref, addr, 1500, managed_done,
                                     &result) == WILL_OK);
            advance(950);
            assert(result.calls == 1 && result.status == WILL_OK);
            assert(write(wakeup[1], "Y", 1) == 1 && !pthread_join(app, NULL));
            assert(*p == 52 + (int)i * 10);
            if (!i) {
                assert(will_mem_acquire(a, ref, 1500, managed_done, &result) ==
                       WILL_OK);
                advance(950);
                assert(result.calls == 2 && result.status == WILL_OK);
            }
        }
        assert(!sigaction(SIGSEGV, &previous, NULL));
        for (int i = 0; i < 2; i++) {
            close(faults[i]);
            close(wakeup[i]);
        }
    } else {
        assert(will_vmem_access(b, ref, 1500, visit_int, &visits) == WILL_OK &&
               !visits);
        advance(950);
        assert(visits == 1);
        if (!scoped) {
            assert(*p == 52);
            fail_write = true;
            result = (address_result_t){0};
            assert(will_mem_acquire(a, ref, 1500, managed_done, &result) ==
                   WILL_OK);
            advance(950);
            assert(result.calls == 1 && result.status != WILL_OK && *p == 52);
            fail_write = false;
        }
        assert(will_vmem_access(b, ref, 1500, visit_int, &visits) == WILL_OK &&
               visits == 2);
    }
    int value = 0;
    assert(will_mem_read(b, ref, 0, &value, sizeof(value)) == WILL_OK &&
           value == 62);
    assert(will_mem_free(b, ref, 1500, managed_done, &result) == WILL_OK);
    advance(250);
    assert(will_vmem_access(b, ref, 1500, visit_int, &visits) ==
           WILL_ERR_STALE);
    isolated = 3;
    advance(800);
    assert(*private_value == 17 && will_local_free(private_value));
}

static void test_managed(const char *scenario) {
    bool direct = !strcmp(scenario, "move_direct");
    bool retry = !strcmp(scenario, "move_retry");
    if (direct || !strcmp(scenario, "move_transfer_loss"))
        managed_page = 8192; /* Non-pool path still uses MOVE_TRANSFER. */
    master = 2;
    size = 4;
    for (uint8_t id = 1; id <= size; id++)
        managed_node(id, 1);
    advance(900);
    will_wdsm_memory_t *a = nodes[1].memory, *b = nodes[3].memory,
                       *c = nodes[4].memory;
    will_mem_ref_t ref;
    address_result_t result = {0};
    unsigned length = direct                                     ? 8192
                      : retry || !strcmp(scenario, "move_chain") ? 4096
                                                                 : 513;
    uint8_t data[8192] = {0}, v = 0;
    assert(will_mem_alloc(a, managed_page + 1, &ref, 1000, managed_done,
                          &result) == WILL_ERR_INVALID);
    assert(will_mem_alloc(a, length, &ref, 1000, managed_done, &result) ==
           WILL_OK);
    advance(200);
    assert(result.calls == 1 && result.status == WILL_OK &&
           ref.address == 0x10000000 && ref.generation == 1);
    check_object(ref, 1, 1, data, length);
    for (unsigned i = 0; i < length; i++)
        data[i] = (uint8_t)(42 + i * 19);
    assert(will_mem_write(a, ref, 0, data, length) == WILL_OK);
    assert(will_mem_read(a, ref, length, &v, 1) == WILL_ERR_INVALID);
    assert(will_mem_free(b, ref, 1000, managed_done, &result) ==
           WILL_ERR_REJECTED);
    result = (address_result_t){0};
    if (!strcmp(scenario, "move_reboot")) {
        managed_node(1, 2);
        advance(1500);
        assert(will_mem_read(nodes[1].memory, ref, 0, &v, 1) ==
               WILL_ERR_NOT_FOUND);
        assert(will_mem_acquire(b, ref, 1000, managed_done, &result) ==
               WILL_OK);
        advance(1500);
        assert(result.calls == 1 && result.status != WILL_OK);
        assert(will_mem_read(b, ref, 0, &v, 1) == WILL_ERR_REJECTED);
        return;
    }
    if (!strcmp(scenario, "move_master")) {
        assert(will_mem_acquire(nodes[master].memory, ref, 2000, managed_done,
                                &result) == WILL_OK);
        advance(1000);
        assert(result.calls == 1 && result.status == WILL_OK);
        check_object(ref, master, 2, data, length);
        assert(will_mem_acquire(c, ref, 2000, managed_done, &result) ==
               WILL_OK);
        advance(1000);
        assert(result.calls == 2 && result.status == WILL_OK);
        check_object(ref, 4, 3, data, length);
        return;
    }
    if (retry) will_wdsm_sparse_send(a, true);
    bool before = !strcmp(scenario, "move_before");
    bool after = !strcmp(scenario, "move_after");
    bool no_ready = !strcmp(scenario, "move_ready_loss");
    bool no_transfer = !strcmp(scenario, "move_transfer_loss");
    bool lost = !strcmp(scenario, "move_loss") || no_ready || no_transfer;
    trace_move = direct || retry || lost;
    if (retry) {
        drops = 1;
        drop_type = WILL_WCP_MOVE_DATA;
    }
    bool recover = !strcmp(scenario, "move_recover");
    bool race = !strcmp(scenario, "move_race");
    fail_write = !strcmp(scenario, "move_rollback");
    if (lost)
        drop_forever = no_ready      ? WILL_WCP_MOVE_READY
                       : no_transfer ? WILL_WCP_MOVE_TRANSFER
                                     : WILL_WCP_MOVE_DATA;
    if (recover || after)
        drop_forever = WILL_WCP_COMMIT;
    duplicate_type = WILL_WCP_MOVE_DATA;
    assert(will_mem_acquire(b, ref, lost ? 250 : 3500, managed_done, &result) ==
           WILL_OK);
    address_result_t other = {0};
    if (race)
        assert(will_mem_acquire(c, ref, 3500, managed_done, &other) == WILL_OK);
    /* Do not expect source fencing before its PREPARE. The target may
     * already have reserved RAM while the source is still the sole writer. */
    for (unsigned elapsed = 0; elapsed < 100 &&
         will_txn_page_state(nodes[1].txn, 0) != WILL_TXN_PREPARING; ++elapsed)
        advance(1);
    will_page_entry_t e;
    assert(will_gaddr_query(nodes[1].addresses, 0, &e) == WILL_OK &&
           e.state == WILL_PAGE_MIGRATING);
    assert(will_mem_write(a, ref, 0, data, 1) == WILL_ERR_BUSY);
    assert(will_mem_read(b, ref, 0, &v, 1) == WILL_ERR_BUSY);
    if (before || after) {
        if (after) {
            advance(170);
            assert(will_txn_state(nodes[master].txn) == WILL_TXN_COMMITTED);
            assert(will_mem_read(a, ref, 0, &v, 1) == WILL_ERR_BUSY);
            assert(will_mem_write(b, ref, 0, data, 1) == WILL_ERR_BUSY);
        } else
            assert(will_txn_state(nodes[master].txn) == WILL_TXN_PREPARING);
        managed_node(master, 2);
        drop_forever = 0;
        advance(1700);
        assert(result.calls == 1 && result.status != WILL_OK);
        check_object(ref, after ? 3 : 1, after ? 2 : 1, data, length);
        return;
    }
    advance(1900);
    assert(result.calls == 1);
    if (race) {
        assert(other.calls == 1 &&
               (result.status == WILL_OK) != (other.status == WILL_OK));
        check_object(ref, result.status == WILL_OK ? 3 : 4, 2, data, length);
        return;
    }
    trace_move = false;
    if (direct) {
        assert(transfers == 1 && ready_reports == 1 && batches == 2);
        assert(payload == length + 2 * 20);
    }
    if (retry) {
        assert(!drops && transfers == 0 && ready_reports == 1 &&
               fragments[0] == 2);
        for (unsigned i = 1; i < 22; i++)
            assert(fragments[i] == 1);
    }
    if (no_ready)
        assert(ready_reports && batches);
    if (no_transfer)
        assert(transfers && !batches && !ready_reports);
    if (fail_write || lost) {
        assert(result.status != WILL_OK);
        check_object(ref, 1, 1, data, length);
        fail_write = false;
        drop_forever = 0;
        assert(will_mem_acquire(b, ref, 2000, managed_done, &result) ==
               WILL_OK);
        advance(1000);
        assert(result.calls == 2);
    }
    assert(result.status == WILL_OK);
    check_object(ref, 3, 2, data, length);
    if (retry) {
        /* The first move above is dense and already includes one dropped DATA
         * fragment. With sparse enabled, it must still use the raw page. */
        will_wdsm_stats_t sa, sb;
        will_wdsm_stats(a, &sa);
        assert(sa.migration_count == 1 && sa.migration_batches == 1 &&
               sa.migration_bytes == 4096 && sa.sparse_sent == 0);
        will_wdsm_sparse_send(a, true);
        will_wdsm_sparse_send(b, true);
        memset(data, 0, length);
        data[0] = 17;
        data[1024] = 31;
        data[4095] = 47;
        assert(will_mem_write(b, ref, 0, data, length) == WILL_OK);
        result = (address_result_t){0};
        drops = 1;
        drop_type = WILL_WCP_MOVE_DATA;
        assert(will_mem_acquire(a, ref, 3500, managed_done, &result) == WILL_OK);
        advance(1900);
        assert(drops == 0 && result.calls == 1 && result.status == WILL_OK);
        check_object(ref, 1, 3, data, length);
        will_wdsm_stats(b, &sb);
        assert(sb.migration_count == 1 && sb.migration_batches == 1 &&
               sb.migration_bytes == 4096 && sb.sparse_sent == 1 &&
               sb.sparse_saved == 4096 - (8 + 3 * 64));
        will_wdsm_stats(a, &sa);
        assert(sa.sparse_received == 1);
        result = (address_result_t){0};
        assert(will_mem_acquire(b, ref, 3500, managed_done, &result) == WILL_OK);
        advance(1900);
        assert(result.calls == 1 && result.status == WILL_OK);
        check_object(ref, 3, 4, data, length);
        will_wdsm_stats(a, &sa);
        will_wdsm_stats(b, &sb);
        assert(sa.migration_count == 2 && sa.migration_batches == 2 &&
               sa.migration_bytes == 8192 && sa.sparse_sent == 1 &&
               sa.sparse_saved == 4096 - (8 + 3 * 64));
        assert(sb.sparse_received == 1);
    }
    if (recover) {
        drop_forever = 0;
        managed_node(master, 2);
        advance(1600);
        check_object(ref, 3, 2, data, length);
        return;
    }
    data[0] = 85;
    assert(will_mem_write(b, ref, 0, data, 1) == WILL_OK);
    assert(will_mem_free(a, ref, 1000, managed_done, &result) ==
           WILL_ERR_REJECTED);
    assert(will_mem_acquire(c, ref, 3000, managed_done, &result) == WILL_OK);
    advance(1500);
    assert(result.status == WILL_OK);
    check_object(ref, 4, retry ? 5 : 3, data, length);
    assert(will_mem_free(c, ref, 1000, managed_done, &result) == WILL_OK);
    advance(200);
    assert(result.status == WILL_OK);
    assert(will_gaddr_query(nodes[1].addresses, 0, &e) == WILL_OK &&
           e.state == WILL_PAGE_FREE && e.generation == 2);
    will_mem_ref_t newer;
    /* Node 1 starts at page zero. Force reuse to exercise stale references. */
    assert(will_mem_alloc(a, 1, &newer, 1000, managed_done, &result) ==
           WILL_OK);
    advance(200);
    assert(newer.address == ref.address && newer.generation == 3);
    assert(will_mem_read(c, ref, 0, &v, 1) == WILL_ERR_STALE);
    assert(will_mem_read(a, newer, 0, &v, 1) == WILL_OK && v == 0);
}

static void test_request_clock(bool pause_master) {
    start_memory();
    node_t *owner = &nodes[3];
    will_gaddr_space_t *space = owner->addresses;
    will_txn_t *leader = nodes[master].txn;
    if (pause_master)
        nodes[master].txn = NULL;
    else
        owner->addresses = NULL;
    advance(200);
    will_page_entry_t entry;
    address_result_t result = {0};
    assert(will_gaddr_query(space, 3, &entry) == WILL_OK);
    assert(will_gaddr_request(space, 3, false, &entry, 100, address_done,
                              &result) == WILL_OK);
    owner->addresses = space;
    /* Let the request reach the coordinator before its next service tick. */
    advance(5);
    nodes[master].txn = leader;
    advance(150);
    assert(result.calls == 1 && result.status == WILL_OK);
    check_cluster(0, 2);
}

static void test_late_release(void) {
    start_memory();
    node_t *owner = &nodes[3];
    will_gaddr_space_t *space = owner->addresses;
    will_page_entry_t entry;
    address_result_t result = {0};
    assert(will_gaddr_query(space, 3, &entry) == WILL_OK);
    /* Success uses COMMIT; a paused caller still observes its deadline. */
    drop_type = WILL_WCP_ADDR_RESULT;
    drops = 1;
    assert(will_gaddr_request(space, 3, false, &entry, 50, address_done,
                              &result) == WILL_OK);
    owner->addresses = NULL;
    advance(150);
    owner->addresses = space;
    advance(1);
    assert(drops == 1 && result.calls == 1);
    assert(result.status == WILL_ERR_TIMEOUT);
    check_cluster(0, 2);
}

static void test_queued_release(void) {
    start_memory();
    will_gaddr_space_t *space = nodes[3].addresses;
    will_page_entry_t entry;
    assert(will_gaddr_query(space, 3, &entry) == WILL_OK);
    address_result_t result = {0};
    blocked = 3;
    assert(will_gaddr_request(space, 3, false, &entry, 100, address_done,
                              &result) == WILL_OK);
    advance(150);
    assert(result.calls == 1 && result.status == WILL_ERR_TIMEOUT);
    blocked = 0;
    advance(200);
    check_cluster(3, 1);
    assert(will_gaddr_request(space, 3, false, &entry, 100, address_done,
                              &result) == WILL_OK);
    advance(200);
    assert(result.calls == 2 && result.status == WILL_OK);
    check_cluster(0, 2);
}

static uint32_t double_u32(will_sched_control_t *control, const uint8_t *bytes,
                           size_t size) {
    assert(will_sched_checkpoint(control) && size == 4);
    return (uint32_t)will_wcp_read_le(bytes, 4) * 2;
}

typedef struct {
    will_wcp_rpc_result_t rpc;
    will_dthread_reply_t reply;
    unsigned calls;
} thread_report_t;

static void thread_done(will_wcp_rpc_result_t result, const uint8_t *bytes,
                        size_t size, void *ctx) {
    thread_report_t *report = ctx;
    report->rpc = result;
    ++report->calls;
    if (result == WILL_WCP_RPC_OK)
        assert(will_dthread_decode(bytes, size, now, &report->reply));
}

static void test_dthread(bool reap_race) {
    master = 1;
    size = 2;
    cluster_node(1, 1);
    cluster_node(2, 1);
    const will_code_unit_t unit = {
        .id = 1,
        .version = 1,
        .abi = 1,
        .provider = 2,
        .byte_size = 1,
        .build_id = {1},
        .sha256 = {1},
    };
    const will_code_function_t function = {
        .id = 100, .unit = 1, .symbol = "double_u32"};
    const will_code_catalog_t catalog = {&unit, &function, 1, 1};
    const will_dthread_entry_t entry = {
        .id = 100,
        .version = 1,
        .resources = {.stack_bytes = 3072, .max_load_permille = 1000},
        .execute = double_u32,
    };
    will_sched_t *scheduler = will_sched_create();
    will_dthread_service_t *service = will_dthread_service_create(
        nodes[2].wcp, nodes[2].txn, scheduler, &catalog, &entry, 1, 0, 2);
    assert(service);
    will_wcp_providers_t providers = {.task = will_dthread_provider,
                                      .ctx = service};
    nodes[1].rpc = will_wcp_rpc_create(nodes[1].wcp, NULL);
    nodes[2].rpc = will_wcp_rpc_create(nodes[2].wcp, &providers);
    assert(nodes[1].rpc && nodes[2].rpc);
    advance(500);
    thread_report_t report = {0};
    will_wcp_rpc_t *rpc = nodes[1].rpc;
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_RESOURCES, 0, 0, 0, NULL,
                             0, 150, thread_done, &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.rpc == WILL_WCP_RPC_OK &&
           report.reply.status == WILL_OK &&
           report.reply.resources.free_slots == 1);
    will_sched_candidate_t candidate = {2, true, report.reply.resources};
    will_node_id_t selected;
    assert(will_sched_choose(&candidate, 1, &entry.resources, now, 120,
                             &selected) == WILL_OK &&
           selected == 2);
    const uint8_t args[] = {42, 0, 0, 0};
    report = (thread_report_t){0};
    duplicate_type = WILL_WCP_TASK_CREATE;
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_CREATE, 1, 100, 1, args,
                             sizeof(args), 150, thread_done,
                             &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.reply.status == WILL_OK &&
           sched_fake_started(scheduler) == 1);
    will_local_thread_t id = report.reply.thread;
    report = (thread_report_t){0};
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_CREATE, 1, 100, 1, args,
                             sizeof(args), 150, thread_done,
                             &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.reply.thread == id &&
           sched_fake_started(scheduler) == 1);
    report = (thread_report_t){0};
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_CREATE, 2, 100, 1, args,
                             sizeof(args), 150, thread_done,
                             &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.reply.status == WILL_ERR_NO_SPACE);
    if (reap_race) {
        sched_fake_finish_after_query(scheduler);
        report = (thread_report_t){0};
        assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_REAP, 1, 0, 0, NULL, 0,
                                 150, thread_done, &report) == WILL_WCP_OK);
        advance(100);
        assert(report.calls == 1 && report.rpc == WILL_WCP_RPC_OK &&
               report.reply.status == WILL_ERR_BUSY);
    } else {
        sched_fake_tick(scheduler);
    }
    report = (thread_report_t){0};
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_QUERY, 1, 0, 0, NULL, 0,
                             150, thread_done, &report) == WILL_WCP_OK);
    advance(100);
    assert(report.reply.state == WILL_THREAD_COMPLETE &&
           report.reply.result == 84);
    report = (thread_report_t){0};
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_REAP, 1, 0, 0, NULL, 0,
                             150, thread_done, &report) == WILL_WCP_OK);
    advance(100);
    assert(report.reply.status == WILL_OK && report.reply.result == 84);
    report = (thread_report_t){0};
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_REAP, 1, 0, 0, NULL, 0,
                             150, thread_done, &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.reply.status == WILL_OK &&
           report.reply.result == 84);

    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_CREATE, 1, 100, 1, args,
                             sizeof(args), 150, thread_done,
                             &report) == WILL_WCP_OK);
    advance(100);
    assert(report.reply.status == WILL_ERR_STALE &&
           sched_fake_started(scheduler) == 1);
    isolated = 2;
    advance(650);
    assert(will_dthread_call(rpc, 2, 1, WILL_DTHREAD_QUERY, 1, 0, 0, NULL, 0,
                             150, thread_done, &report) == WILL_WCP_OFFLINE);
    will_wcp_rpc_destroy(nodes[2].rpc);
    nodes[2].rpc = NULL;
    assert(will_dthread_service_destroy(service) == WILL_OK);
    assert(will_sched_destroy(scheduler) == WILL_OK);
}

static void code_seen(will_wcp_rpc_result_t result, const uint8_t *data,
                      size_t size, void *ctx) {
    unsigned *count = ctx;
    assert(result == WILL_WCP_RPC_OK && size == 1024);
    for (unsigned i = 0; i < size; ++i)
        assert(data[i] == (uint8_t)i);
    ++*count;
}

static void code_batch_seen(will_wcp_rpc_result_t result, const uint8_t *data,
                            size_t size, void *ctx) {
    unsigned *count = ctx;
    assert(result == WILL_WCP_RPC_OK && size == 8184);
    for (unsigned i = 0; i < size; ++i)
        assert(data[i] == (uint8_t)i);
    ++*count;
}

static uint32_t local_worker(will_sched_control_t *control, void *arg) {
    assert(will_sched_checkpoint(control));
    return *(const uint32_t *)arg;
}

static void runtime_completion(void *ctx, will_node_id_t worker,
                               will_epoch_t epoch, will_request_id_t request,
                               will_local_thread_t thread,
                               will_local_state_t state, uint32_t result) {
    unsigned *count = ctx;
    assert(worker == 2 && epoch == 1 && request == 1 && thread &&
           state == WILL_THREAD_COMPLETE && result == 84);
    ++*count;
}

static bool apply_increment(uint8_t *scratch, uint32_t n, uint32_t arg, uint32_t *result) {
    assert(n==4096);
    *result=++scratch[4095];
    return arg==1;
}
static void applied(will_wcp_rpc_result_t rc,const uint8_t *bytes,size_t n,void *ctx) {
    assert(rc==WILL_WCP_RPC_OK && n==5);
    unsigned *calls=ctx;
    assert(bytes[0]==(*calls<3?0:3));
    if(*calls<3) assert(will_wcp_read_le(bytes+1,4)==1);
    ++*calls;
}
#include "willos/telemetry/snapshot.h"
static void test_runtime(void) {
    will_runtime_t *local = will_runtime_open(NULL);
    assert(local && will_runtime_state(local) == WILL_RUNTIME_LOCAL);
    assert(!will_runtime_members(local) && !will_runtime_addresses(local));
    will_sched_t *scheduler = will_runtime_scheduler(local);
    const will_sched_requirements_t requirements = {.stack_bytes = 3072,
                                                    .max_load_permille = 1000};
    uint32_t expected = 83, result;
    will_local_thread_t thread;
    assert(will_sched_spawn(scheduler, &requirements, 0, 2, local_worker,
                            &expected, &thread) == WILL_OK);
    sched_fake_tick(scheduler);
    will_local_state_t state;
    assert(will_sched_query(scheduler, thread, &state, &result) == WILL_OK);
    assert(state == WILL_THREAD_COMPLETE && result == expected);
    assert(will_sched_reap(scheduler, thread) == WILL_OK);
    assert(will_runtime_close(local) == WILL_OK);

    master = 1;
    size = 2;
    static uint8_t data[8192];
    for (unsigned i = 0; i < sizeof(data); ++i)
        data[i] = (uint8_t)i;
    will_code_unit_t unit = {
        .id = 5,
        .version = 1,
        .provider = 2,
        .abi = 1,
        .byte_size = sizeof(data),
        .build_id = {1},
        .sha256 = {1},
    };
    const will_code_function_t function = {
        .id = 100, .unit = 5, .symbol = "double_u32"};
    const will_code_catalog_t catalog = {&unit, &function, 1, 1};
    const will_runtime_code_t code = {5, data, sizeof(data)};
    const will_dthread_entry_t entry = {
        .id = 100,
        .version = 1,
        .resources = {.stack_bytes = 3072, .max_load_permille = 1000},
        .execute = double_u32,
    };
    will_runtime_config_t config = {
        .network = node_config(2, 1, false),
        .master = 1,
        .roster = 3,
        .page_size = 4096,
        .catalog = &catalog,
        .code = &code,
        .code_count = 1,
        .entries = &entry,
        .entry_count = 1,
    };
    assert(!will_runtime_open(&config) && !nodes[2].opened);
    assert(SHA256(data, sizeof(data), unit.sha256));
    config.page_size = 123;
    assert(!will_runtime_open(&config));
    assert(nodes[2].opened == 1 && nodes[2].closed == 1);
    config.page_size = 4096;
    will_code_page_t page={.unit=unit};
    page.unit.logical_address=WILL_CODE_BASE;
    static uint8_t padded_page[WILL_CODE_SIZE];
    memcpy(padded_page, data, sizeof(data));
    assert(SHA256(padded_page, sizeof(padded_page), page.unit.sha256));
    const will_code_manifest_t pages={.pages=&page,.count=1};
    const will_apply_entry_t method={1,1,apply_increment};
    config.methods=&method;
    config.method_count=1;
    config.pages=&pages;config.images=&code;config.image_count=1;
    nodes[2].runtime = will_runtime_open(&config);
    assert(nodes[2].runtime);
    nodes[2].wcp = will_runtime_transport(nodes[2].runtime);
    config.network = node_config(1, 1, false);
    config.image_count = config.code_count = config.entry_count = 0;
    unsigned completions = 0;
    config.completed = runtime_completion;
    config.completion_ctx = &completions;
    nodes[1].runtime = will_runtime_open(&config);
    assert(nodes[1].runtime);
    nodes[1].wcp = will_runtime_transport(nodes[1].runtime);
    assert(will_runtime_state(nodes[1].runtime) == WILL_RUNTIME_SYNCHRONIZING);
    advance(500);
    assert(will_runtime_state(nodes[1].runtime) == WILL_RUNTIME_ACTIVE);
    assert(will_runtime_state(nodes[2].runtime) == WILL_RUNTIME_ACTIVE);
    assert(will_runtime_addresses(nodes[1].runtime) &&
           will_runtime_memory(nodes[2].runtime));
    unsigned count = 0;
    will_wdsm_memory_t *owner=will_runtime_memory(nodes[2].runtime);
    address_result_t allocated={0};
    will_mem_ref_t ref;
    assert(!will_mem_alloc(owner,4096,&ref,1000,node_two_done,&allocated));
    advance(300);
    assert(allocated.calls==1 && allocated.status==WILL_OK);
    unsigned calls=0;
    will_apply_request_t apply={ref,2,1,1,1,0,4096,1,1,1};
    for(unsigned i=0;i<4;i++){
        if(i==3){ apply.request++; apply.argument=0; }
        assert(!will_runtime_apply(nodes[1].runtime,&apply,i==2,300,applied,&calls));
        advance(150);
        assert(calls==i+1);
        uint8_t byte=0;
        assert(!will_mem_read(owner,ref,4095,&byte,1) && byte==1);
    }
    assert(will_runtime_code(nodes[1].runtime, unit.id, 0, 300, code_seen,
                             &count) == WILL_WCP_OK);
    advance(200);
    assert(count == 1);
    will_wcp_peer_limits_t code_limits;
    assert(will_wcp_peer_limits(nodes[1].wcp, 2, &code_limits));
    assert(code_limits.frame_limit == (wide ? 1470u : 250u) && code_limits.max_message == 8192);
    assert(will_runtime_page_batch(nodes[1].runtime, 2) == 8184);
    assert(will_runtime_page_request(nodes[1].runtime,&page,0,1024,300,code_seen,&count)==WILL_WCP_OK);
    advance(200);assert(count==2);
    assert(will_runtime_page_request(nodes[1].runtime,&page,0,8185,300,code_batch_seen,&count)==WILL_WCP_INVALID);
    assert(will_runtime_page_request(nodes[1].runtime,&page,0,8184,3000,code_batch_seen,&count)==WILL_WCP_OK);
    advance(2500);assert(count==3);count=1;
    thread_report_t report = {0};
    const uint8_t args[] = {42, 0, 0, 0};
    assert(will_runtime_thread(nodes[1].runtime, 2, 1, WILL_DTHREAD_CREATE, 1,
                               100, 1, args, sizeof(args), 300, thread_done,
                               &report) == WILL_WCP_OK);
    advance(100);
    assert(report.calls == 1 && report.reply.status == WILL_OK &&
           completions == 0);
    duplicate_type = WILL_WCP_TASK_NOTIFY;
    sched_fake_tick(will_runtime_scheduler(nodes[2].runtime));
    advance(100);
    assert(completions == 1);
    will_telemetry_snapshot_t sample;
    char csv[384];
    assert(will_telemetry_sample(nodes[1].runtime, &sample));
    assert(sample.tx_frames && sample.rpc_ok >= 6 && !sample.storage_failed);
    int written = will_telemetry_csv(csv, sizeof(csv), now, &sample);
    assert(written > 0 && written < (int)sizeof(csv) && !strncmp(csv, "will_v2,", 8));
    will_telemetry_extended_t ext;
    assert(will_telemetry_sample_extended(nodes[1].runtime, &ext));
    assert(ext.base.tx_frames == ext.net.tx_frames &&
           ext.state == WILL_RUNTIME_ACTIVE && ext.owner.calls);

    duplicate_type = 0;
    isolated = 2;
    advance(650);
    assert(will_runtime_state(nodes[1].runtime) == WILL_RUNTIME_SYNCHRONIZING);
    assert(will_runtime_code(nodes[1].runtime, unit.id, 0, 300, code_seen,
                             &count) == WILL_WCP_OFFLINE);
    for (unsigned id = 1; id <= size; ++id) {
        assert(will_runtime_close(nodes[id].runtime) == WILL_OK);
        nodes[id].runtime = NULL;
        nodes[id].wcp = NULL;
    }
    assert(nodes[2].opened == 2 && nodes[2].closed == 2);
}

static void test_cluster_board(unsigned total) {
    master = 1;
    size = total;
    for (unsigned id = 1; id <= size; ++id) {
        start_node(id, 1, false);
        assert(cluster_init(&cluster_tests[id], nodes[id].wcp, master,
                            (1u << size) - 1));
    }
    advance(2000);
    for (unsigned id = 1; id <= size; ++id) {
        assert(cluster_tests[id].passed);
        cluster_destroy(&cluster_tests[id]);
    }
}

void test_pma_transport(void);
#include "member_cases.inc"
#include "runtime_cases.inc"
#include "txn_cases.inc"
#include "directory256_cases.inc"
#include "pool256_cases.inc"
#include "wdsm_cases.inc"

#include "ownership_gate_cases.inc"
#include "peer_pages_cases.inc"
#ifdef CONFIG_WILL_CLUSTER_NINE
#include "peer_nine_cases.inc"
#endif
#include "profile_cases.inc"
#include "fetch_pressure_cases.inc"
#include "fanout_cases.inc"
#include "gaddr_pressure_cases.inc"
#include "wdsm_pressure_cases.inc"
#include "serial_channel_cases.inc"
#include "feedback_grace_cases.inc"
#include "multi_rto_cases.inc"
#include "multi_fragment_cases.inc"
#include "feedback_priority_cases.inc"
#include "phy_policy_cases.inc"
#include "peer_pressure_cases.inc"
#include "time_sync_cases.inc"
#include "wcode_plan_cases.inc"
#include "wcp_trace_cases.inc"
#include "txn_batch_cases.inc"
#include "fetch_batch_cases.inc"
#include "rpc_round_cases.inc"
#include "network_guard_cases.inc"
void test_radio_drain(void);
void test_ack_batch(void);
void test_piggyback(void);
#include "offload_cases.inc"

int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3);
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef CONFIG_WILL_CLUSTER_NINE
    if (!strcmp(argv[1], "broadcast_capacity")) {
        test_broadcast_capacity();
        for (unsigned i=1;i<=size;++i) will_wcp_destroy(nodes[i].wcp);
        return 0;
    }
    if (!strncmp(argv[1],"nine_",5)) {
        test_peer_nine(argv[1]+5,argc==3?(uint32_t)strtoul(argv[2],NULL,10):0);
        for (unsigned i=1;i<=size;++i) {
            will_wdsm_memory_destroy(nodes[i].memory); will_gaddr_destroy(nodes[i].addresses);
            will_txn_destroy(nodes[i].txn); will_wcp_destroy(nodes[i].wcp);
        }
        return 0;
    }
#endif
    if (!strcmp(argv[1], "peer_guarded")) test_peer_guarded();
    else if (!strcmp(argv[1], "peer_small_page")) test_peer_small_page();
    else if (!strcmp(argv[1], "peer_pages_fast") || !strcmp(argv[1],"peer_pages_serial"))
        test_peer_fast(!strcmp(argv[1],"peer_pages_serial"));
    else if (!strcmp(argv[1],"peer_taken_clean")) test_peer_taken(0);
    else if (!strcmp(argv[1],"peer_taken_disabled")) test_peer_taken(1);
    else if (!strcmp(argv[1],"peer_taken_unilateral")) test_peer_taken(2);
    else if (!strcmp(argv[1],"peer_taken_busy")) test_peer_taken(3);
    else if (!strcmp(argv[1],"peer_taken_loss")) {
        taken_cap_mask=UINT16_MAX; test_peer_lost_ack();
    }
    else if (!strcmp(argv[1],"peer_taken_reboot")) {
        taken_cap_mask=UINT16_MAX; test_peer_reboot();
    }
    else if (!strcmp(argv[1],"peer_taken_crc")) {
        taken_cap_mask=UINT16_MAX; test_peer_crc_timeout();
    }
    else if (!strcmp(argv[1],"peer_pages_ack")) test_peer_lost_ack();
    else if (!strcmp(argv[1],"peer_pages_query_retry")) test_peer_query_retry();
    else if (!strcmp(argv[1],"peer_pages_offline")) test_peer_offline();
    else if (!strcmp(argv[1],"peer_pages_runtime")) test_peer_runtime();
    else if (!strcmp(argv[1],"peer_pages_free")) test_peer_free_away();
    else if (!strcmp(argv[1],"peer_pages_lock")) test_peer_lock_fetch();
    else if (!strcmp(argv[1],"peer_pages_chain")) test_peer_chain();
    else if (!strcmp(argv[1],"peer_pages_reboot")) test_peer_reboot();
    else if (!strcmp(argv[1],"peer_pages_reorder")) test_peer_crc_timeout();
    else if (!strcmp(argv[1],"peer_pages_bench") || !strcmp(argv[1],"legacy_pages_bench"))
        test_peer_bench(!strcmp(argv[1],"peer_pages_bench"));
    else if (!strcmp(argv[1],"peer_pipeline_1")) test_peer_pipeline(false,1,false);
    else if (!strcmp(argv[1],"peer_pipeline_2")) test_peer_pipeline(false,2,false);
    else if (!strcmp(argv[1],"peer_pipeline_4")) test_peer_pipeline(false,4,false);
    else if (!strcmp(argv[1],"peer_pipeline_4_on")) test_peer_pipeline(true,4,false);
    else if (!strcmp(argv[1],"peer_pipeline_fault")) test_peer_pipeline(true,4,true);
    else if (!strcmp(argv[1],"multifrag_bidi")) test_multifrag_bidi(true);
    else if (!strcmp(argv[1],"multifrag_bidi_clean")) test_multifrag_bidi(false);
    else if (!strcmp(argv[1],"singlefast_off") || !strcmp(argv[1],"singlefast_on")) test_single_fast(!strcmp(argv[1],"singlefast_on"));
    else if (!strncmp(argv[1],"multifrag_paced_",16)) test_multifrag_paced(argv[1]+16);
    else if (!strcmp(argv[1],"receipt_wake_off")) test_receipt_wake(false,false,false);
    else if (!strcmp(argv[1],"receipt_wake_on")) test_receipt_wake(true,false,false);
    else if (!strcmp(argv[1],"receipt_wake_timeout")) test_receipt_wake(true,true,false);
    else if (!strcmp(argv[1],"receipt_wake_clean_off")) test_receipt_wake(false,false,true);
    else if (!strcmp(argv[1],"receipt_wake_clean_on")) test_receipt_wake(true,false,true);
    else if (!strcmp(argv[1],"receipt_wake_unpressured")) test_receipt_wake_unpressured();
    else if (!strncmp(argv[1],"receipt_drain_",14)) test_receipt_drain(argv[1]+14);
    else if (!strncmp(argv[1],"receipt_proof_",14)) test_receipt_proof(argv[1]+14);
    else if (!strcmp(argv[1],"peer_fifo_off")) test_peer_fifo(false,false);
    else if (!strcmp(argv[1],"peer_fifo_on")) test_peer_fifo(true,false);
    else if (!strcmp(argv[1],"peer_fifo_stall")) test_peer_fifo(true,true);
    else if (!strncmp(argv[1],"multifrag_",10)) test_multi_fragment(argv[1]+10);
    else if (!strcmp(argv[1], "first_alloc"))
        test_pma_transport();
    else if (!strcmp(argv[1], "radio_drain"))
        test_radio_drain();
    else if (!strcmp(argv[1], "ack_batch"))
        test_ack_batch();
    else if (!strcmp(argv[1], "piggyback")) test_piggyback();
    else if (!strcmp(argv[1], "txn_batch"))
        test_txn_batch();
    else if (!strcmp(argv[1], "txn_batch_fault"))
        test_txn_batch_fault();
    else if (!strcmp(argv[1], "fetch_batch"))
        test_fetch_batch();
    else if (!strcmp(argv[1], "rpc_rounds"))
        test_rpc_rounds();
    else if (!strcmp(argv[1], "profile"))
        test_profile();
    else if (!strcmp(argv[1], "direct_batch_gate"))
        test_direct_batch_gate();
    else if (!strcmp(argv[1], "staged_move"))
        test_staged_move();
    else if (!strcmp(argv[1], "direct_fence"))
        test_direct_fence();
    else if (!strcmp(argv[1], "distributed_alloc"))
        test_distributed_alloc();
    else if (!strcmp(argv[1], "direct_vote") || !strcmp(argv[1], "direct_reorder"))
        test_direct_vote(!strcmp(argv[1], "direct_reorder"));
    else if (!strcmp(argv[1], "wdsm_parallel"))
        test_wdsm_parallel();
    else if (!strcmp(argv[1], "serial_single_fetch") ||
             !strcmp(argv[1], "serial_single_move") ||
             !strcmp(argv[1], "serial_pressure") ||
             !strcmp(argv[1], "serial_runtime_pressure"))
        test_serial_channel(argv[1], !strcmp(argv[1], "serial_runtime_pressure"));
    else if (!strcmp(argv[1], "phy_policy_mixed")) test_phy_policy(0);
    else if (!strcmp(argv[1], "phy_policy_fixed6")) test_phy_policy(1);
    else if (!strcmp(argv[1], "phy_policy_fixed24")) test_phy_policy(2);
    else if (!strcmp(argv[1], "phy_policy_lease")) test_phy_policy(3);
    else if (!strcmp(argv[1], "phy_policy_peer_fixed")) test_phy_policy(4);
    else if (!strcmp(argv[1], "peer_pressure_guard_off") || !strcmp(argv[1], "peer_pressure_guard_on"))
        test_peer_pressure(!strcmp(argv[1], "peer_pressure_guard_on"));
    else if (!strcmp(argv[1], "adaptive_peer_baseline")) { peer_adaptive_case=1; test_peer_pressure(false); }
    else if (!strcmp(argv[1], "adaptive_peer_combo")) { peer_adaptive_case=2; test_peer_pressure(false); }
    else if (!strcmp(argv[1], "time_sync_idle_legacy") || !strcmp(argv[1], "time_sync_idle_consumer"))
        test_time_sync_idle(!strcmp(argv[1], "time_sync_idle_consumer"));
    else if (!strcmp(argv[1], "time_sync_clock"))
        test_time_sync_clock();
    else if (!strcmp(argv[1], "time_sync_runtime_legacy") || !strcmp(argv[1], "time_sync_runtime_consumer"))
        test_time_sync_runtime(!strcmp(argv[1], "time_sync_runtime_consumer"));
    else if (!strcmp(argv[1], "wcode_plan"))
        test_wcode_plan(false);
    else if (!strcmp(argv[1], "wcode_piggyback")) test_wcode_plan(true);
    else if (!strcmp(argv[1], "wcp_trace"))
        test_wcp_trace();
    else if (!strcmp(argv[1], "lane_preflight"))
        test_lane_preflight();
    else if (!strcmp(argv[1], "feedback_grace_off"))
        test_feedback_grace(false);
    else if (!strcmp(argv[1], "feedback_grace_on"))
        test_feedback_grace(true);
    else if (!strcmp(argv[1], "multi_rto_off"))
        test_multi_rto(false);
    else if (!strcmp(argv[1], "multi_rto_on"))
        test_multi_rto(true);
    else if (!strcmp(argv[1], "credit_event"))
        test_credit_event();
    else if (!strcmp(argv[1], "feedback_observed"))
        test_feedback_observed();
    else if (!strcmp(argv[1], "feedback_priority"))
        test_feedback_priority();
    else if (!strcmp(argv[1], "feedback_window_schedule"))
        test_feedback_window_schedule();
    else if (!strcmp(argv[1], "feedback_loss"))
        test_feedback_loss();
    else if (!strcmp(argv[1], "wdsm_pressure"))
        test_wdsm_pressure();
    else if (!strcmp(argv[1], "wdsm_runtime_pressure"))
        test_wdsm_runtime_pressure();
    else if (!strcmp(argv[1], "fetch_pressure"))
        test_fetch_pressure();
    else if (!strcmp(argv[1], "fetch_backpressure"))
        test_fetch_backpressure();
    else if (!strcmp(argv[1], "txn_fanout"))
        test_txn_fanout();
    else if (!strcmp(argv[1], "gaddr_pressure"))
        test_gaddr_pressure();
    else if (!strcmp(argv[1], "quorum"))
        test_quorum();
    else if (!strcmp(argv[1], "quorum_view_confirmation"))
        test_quorum_view_confirmation();
    else if (!strcmp(argv[1], "quorum_majority_four"))
        test_quorum_majority_four();
    else if (!strcmp(argv[1], "term"))
        test_term();
    else if (!strcmp(argv[1], "view_diff"))
        test_view_diff();
    else if (!strcmp(argv[1], "runtime_replay_ready"))
        test_runtime_replay_ready();
    else if (!strcmp(argv[1], "network_guard_on") ||
             !strcmp(argv[1], "network_guard_off"))
        test_network_guard(!strcmp(argv[1], "network_guard_on"));
    else if (!strcmp(argv[1], "access_intent"))
        test_access_intent();
    else if (!strcmp(argv[1], "txn_store"))
        test_txn_store();
    else if (!strcmp(argv[1], "txn_store_fault"))
        test_txn_store_fault();
    else if (!strcmp(argv[1], "txn_transparent_layout"))
        test_txn_transparent_layout();
    else if (!strcmp(argv[1], "txn_store_bootstrap"))
        test_txn_store_bootstrap();
    else if (!strcmp(argv[1], "directory256"))
        test_directory256(false);
    else if (!strcmp(argv[1], "directory256_wide8"))
        test_directory256(true);
    else if (!strcmp(argv[1], "pool256"))
        test_pool256();
    else if (!strcmp(argv[1], "txn_store_group"))
        test_txn_store_group();
    else if (!strncmp(argv[1], "v2_", 3))
        test_v2(argv[1]);
    else if (!strcmp(argv[1], "wide_contention"))
        test_wide_contention();
    else if (!strcmp(argv[1], "wide_runtime")) {
        wide = true;
        test_runtime();
    } else if (!strcmp(argv[1], "wide8")) {
        wide = true;
        test_board(8, false);
    } else if (!strcmp(argv[1], "wide_loss"))
        test_wide_loss();
    else if (!strcmp(argv[1], "wide") || !strcmp(argv[1], "mixed")) {
        wide = true;
        mixed = !strcmp(argv[1], "mixed");
        test_board(2, false);
        assert(max_fragments == (mixed ? 43u : 6u));
        assert(max_bytes == (mixed ? 250u : 1470u));
        for (unsigned i = 1; i <= 2; ++i) {
            will_wcp_stats_t stats;
            will_wcp_stats(nodes[i].wcp, &stats);
            assert((stats.compact_rx > 0) == !mixed);
        }
    } else if (!strcmp(argv[1], "wide_rpc")) {
        wide = true;
        test_rpc();
        assert(max_fragments == 3);
    } else if (!strcmp(argv[1], "local_heap"))
        test_private_heap();
    else if (!strncmp(argv[1], "vmem_", 5))
        test_vmem(argv[1]);
    else if (!strncmp(argv[1], "move_", 5))
        test_managed(argv[1]);
    else if (!strcmp(argv[1], "star2"))
        test_cluster_board(2);
    else if (!strcmp(argv[1], "star4"))
        test_cluster_board(4);
    else if (!strcmp(argv[1], "star8"))
        test_cluster_board(8);
    else if (!strcmp(argv[1], "runtime"))
        test_runtime();
    else if (!strncmp(argv[1], "offload_", 8)) test_offload(argv[1] + 8);
    else if (!strcmp(argv[1], "dthread"))
        test_dthread(false);
    else if (!strcmp(argv[1], "reap_race"))
        test_dthread(true);
    else if (!strcmp(argv[1], "fragment_timeout"))
        test_fragment_timeout(false, WILL_WCP_P1);
    else if (!strcmp(argv[1], "lost_cancel"))
        test_fragment_timeout(true, WILL_WCP_P1);
    else if (!strcmp(argv[1], "replay_order"))
        test_replay_order();
    else if (!strcmp(argv[1], "late_release"))
        test_late_release();
    else if (!strcmp(argv[1], "cross_priority"))
        test_fragment_timeout(true, WILL_WCP_P2);
    else if (!strcmp(argv[1], "rpc_clock"))
        test_rpc_clock(false);
    else if (!strcmp(argv[1], "late_rpc"))
        test_rpc_clock(true);
    else if (!strcmp(argv[1], "address_clock"))
        test_request_clock(false);
    else if (!strcmp(argv[1], "txn_clock"))
        test_request_clock(true);
    else if (!strcmp(argv[1], "queued_release"))
        test_queued_release();
    else if (!strcmp(argv[1], "addresses"))
        test_addresses();
    else if (!strcmp(argv[1], "cluster"))
        test_cluster(3);
    else if (!strcmp(argv[1], "cluster8"))
        test_cluster(8);
    else if (!strcmp(argv[1], "codec"))
        test_codec();
    else if (!strcmp(argv[1], "pair"))
        test_pair();
    else if (!strcmp(argv[1], "four"))
        test_mesh(4);
    else if (!strcmp(argv[1], "mesh"))
        test_mesh(8);
    else if (!strcmp(argv[1], "rpc"))
        test_rpc();
    else if (!strcmp(argv[1], "peer_serial_order"))
        test_peer_serial_order();
    else if (!strcmp(argv[1], "broadcast_security"))
        test_broadcast_security();
    else if (!strcmp(argv[1], "security"))
        test_security();
    else if (!strcmp(argv[1], "board2"))
        test_board(2, false);
    else if (!strcmp(argv[1], "board4"))
        test_board(4, false);
    else if (!strcmp(argv[1], "board8"))
        test_board(8, false);
    else if (!strcmp(argv[1], "board_bad_key"))
        test_board(2, true);
    else
        assert(false);
    for (unsigned i = 1; i <= size; ++i) {
        will_wdsm_memory_destroy(nodes[i].memory);
        will_gaddr_destroy(nodes[i].addresses);
        will_txn_destroy(nodes[i].txn);
        will_wcp_rpc_destroy(nodes[i].rpc);
        will_wcp_destroy(nodes[i].wcp);
    }
    printf("PASS %s\n", argv[1]);
}
