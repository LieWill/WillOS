#pragma once
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#if defined(CONFIG_WILL_PMA_BUDDY) || (defined(CONFIG_SPIRAM) && !defined(CONFIG_WILL_PSRAM_WINDOW))
#define WILL_WCP_EXTERNAL_BULK 1
#endif
#endif
#include "willos/net/wcp.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    TX_SLOTS = 24,
    CONTROL_SLOTS = 16,
    RX_SLOTS = 2,
    WINDOW = 4,
    ATTEMPTS = 4,
    PIGGY_CAP = 0x8000,
    P2P_ACK_CAP = 0x4000,
    P2P_TAKEN_CAP = 0x2000,
    MULTIFRAG_CAP = 0x1000,
    CONTROL_MUX_CAP = 0x0800,
    BUNDLE_OFFER = 0x07ff, /* impossible actual frame_limit */
    BUNDLE_EXT_V1 = 0xb101,
    BUNDLE_CHILDREN = 4,
    BUNDLE_CHILD_MAX = 128,
    PIGGY_MAX = 26,
    PIGGY_HOLD_MS = 2
};
typedef struct {
    uint32_t high;
    uint64_t seen, accepted;
} replay_t;
/* RTT is bounded to 500 ms; scaled mean/variation fit uint16_t. */
typedef struct {
    uint16_t srtt8, variance4, rto;
} multi_rto_t;
/* Public deployment configuration is only consumed at create. Retain
 * the runtime policy and transport by value, not a second peer/LMK table. */
typedef struct {
    uint64_t epoch;
    will_wcp_transport_t transport;
    will_time_sync_policy_t time_sync_policy;
    uint16_t frame_limit, heartbeat_ms, retry_ms, slot_ms;
    uint16_t control_guard_ms, compact_feedback_grace_ms;
    uint8_t local_id, time_reference, slot_count;
    bool secure, timeslots, multi_rto, piggyback, control_mux, control_bundle, clock_consumer, p2p_taken_ack;
    bool multi_fragment;
} net_config_t;
static inline net_config_t net_config_from_public(const will_wcp_config_t *c) {
    return (net_config_t){.epoch = c->epoch, .transport = c->transport,
        .time_sync_policy = c->time_sync_policy, .frame_limit = c->frame_limit,
        .heartbeat_ms = c->heartbeat_ms, .retry_ms = c->retry_ms, .slot_ms = c->slot_ms,
        .control_guard_ms = c->control_guard_ms,
        .compact_feedback_grace_ms = c->compact_feedback_grace_ms,
        .local_id = c->local_id, .time_reference = c->time_reference,
        .slot_count = c->slot_count, .secure = c->secure, .timeslots = c->timeslots,
        .multi_rto = c->multi_rto, .piggyback = c->piggyback, .control_mux = c->control_mux, .control_bundle = c->control_bundle,
        .clock_consumer = c->clock_consumer, .p2p_taken_ack = c->p2p_taken_ack,
        .multi_fragment = c->multi_fragment};
}
typedef struct { uint8_t id, mac[6]; } net_peer_identity_t;
static inline net_peer_identity_t net_peer_identity(const will_wcp_peer_t *p) {
    net_peer_identity_t identity = {.id = p->id};
    memcpy(identity.mac, p->mac, sizeof(identity.mac));
    return identity;
}
typedef struct {
    net_peer_identity_t config;
    will_wcp_node_status_t status;
    uint8_t key[32];
    uint32_t srtt8, variance4;
    uint16_t rto;
    multi_rto_t multi_rto[3];
    uint64_t last_activity_tx;
    uint32_t challenge, sequence[3], heartbeat_rx;
    uint32_t cancelled_sequence, cancelled_second_sequence, multifrag_last_ticket;
    uint8_t cancelled_lane, cancelled_second_lane, multifrag_backoff;
    uint64_t next_probe, time_sent, clock_sample;
    replay_t replay[3];
    uint32_t broadcast_rx, liveness_rx[4];
    uint64_t last_rx;
    bool has_last_rx, p2p_ack, p2p_taken_ack, multi_fragment;
} peer_t;
typedef struct {
    uint8_t dst, type, priority, count;
    bool reliable, reserved;
    bool multi_active, multi_tainted, multi_probe_used, multi_probe_reported, multi_backed_off;
    bool multifrag_pressured, multifrag_bidi_deferred;
    uint8_t multi_anchor, multi_sampled_anchor, multi_window_anchor; /* 1-based, 0 unset */
    uint32_t multi_fresh_ms, multi_window_ms; /* wraps, bounded by ticket lifetime */
    uint64_t expires;
    uint16_t stride, length;
    uint32_t ticket, sequence, transaction;
    uint64_t enqueued, first_sent, sent, acknowledged;
    uint64_t fast, busy_until;
    uint64_t deadline[64];
    uint8_t attempts[64];
    uint8_t piggy_size, piggy[PIGGY_MAX]; /* retained through a carrier retry */
    uint8_t *data;
    uint8_t local[256];
    will_wcp_complete_t done;
    void *ctx;
} tx_t;
typedef struct {
    uint8_t dst, type, length;
    uint32_t sequence, transaction;
    uint64_t target, hold_until;
    uint8_t data[25];
} control_t;
typedef struct {
    will_wcp_header_t header;
    uint64_t received, updated, report_due;
    uint64_t feedback_quiet_limit;
    uint8_t feedback_seen, feedback_reason;
    size_t length;
    uint8_t data[WILL_WCP_MAX_MESSAGE];
} assembly_t;

#ifdef WILL_WCP_EXTERNAL_BULK
/* Task-owned transport queues, not DMA descriptors. Keep peer configuration
 * and authentication keys in the internal WCP object. */
typedef struct {
    tx_t tx[TX_SLOTS];
    uint8_t payload[4][WILL_WCP_MAX_MESSAGE];
    assembly_t rx[RX_SLOTS];
} net_bulk_t;
#endif

struct will_wcp {
    uint32_t progress;
    net_config_t config;
    will_wcp_stats_t stats;
    will_wcp_trace_t *trace;
    peer_t peers[WILL_WCP_MAX_NODES + 1];
#ifdef WILL_WCP_EXTERNAL_BULK
    net_bulk_t *bulk;
    tx_t *tx;
    uint8_t (*payload)[WILL_WCP_MAX_MESSAGE];
#else
    tx_t tx[TX_SLOTS];
    uint8_t payload[4][WILL_WCP_MAX_MESSAGE];
#endif
    bool occupied[4];
    uint8_t expanded[WILL_WCP_MAX_FRAME + WILL_WCP_HEADER - WILL_WCP_SHORT_HEADER];
    control_t control[CONTROL_SLOTS];
#ifdef WILL_WCP_EXTERNAL_BULK
    assembly_t *rx;
#else
    assembly_t rx[RX_SLOTS];
#endif
    struct {
        will_wcp_handler_t fn;
        void *ctx;
    } handlers[WILL_WCP_TYPE_COUNT];
    uint64_t now;
    uint32_t next_ticket, control_sequence;
    unsigned turn, control_count, control_burst;
    uint8_t guard_cooldown, multifrag_policy;
    bool lane_preflight, credit_wait, credit_blocked[2];
    uint8_t credit_lane[2], credit_type[2];
    uint64_t credit_since[2];
    bool draining_feedback;
    bool (*rx_ready_pending)(void *);
    void (*rx_ready_notify)(void *);
    void *rx_ready_ctx;
    uint64_t feedback_enqueue_us, feedback_dispatch_us;
    bool feedback_priority, control_mux_enabled, control_bundle_enabled;
    uint8_t feedback_overtakes;
    uint32_t rtt[128];
    size_t frame_limit, large, control_cursor;
    uint32_t broadcast_sequence;
    uint16_t bulk_rto_floor;
    bool page_mode, multifrag_enabled;
    bool single_fast;
    bool data_headroom,headroom_ready,peer_fairness,headroom_business_only;
    uint8_t peer_turn[3];
    bool implicit_ack, taken_submitted, taken_ack_enabled, adaptive, running, stopping, started_before;
};

/* The ESP-NOW owner dispatches RX before advancing the transport's
 * logical ms clock. A short hold is measured at actual enqueue/decision,
 * not the previous owner iteration. Simulator-only adapters fall back
 * to the same logical clock they already use for deadlines. */
static inline uint64_t net_piggy_now(const will_wcp_t *w) {
    uint64_t now = w->now;
    if (w->config.transport.deadline_now_ms) {
        uint64_t fresh = w->config.transport.deadline_now_ms(w->config.transport.ctx);
        if (fresh > now) now = fresh;
    }
    return now;
}

static inline unsigned net_multi_class(unsigned count) {
    return count <= 3 ? 0 : count <= 6 ? 1 : 2;
}
static inline uint16_t net_multi_rto(const peer_t *p, unsigned count) {
    uint16_t learned=p->multi_rto[net_multi_class(count)].rto;
    return learned ? learned : p->rto > 60 ? p->rto : 60;
}

static inline uint64_t bit(unsigned index) { return UINT64_C(1) << index; }

static inline uint64_t full(unsigned count) {
    return count == 64 ? UINT64_MAX : bit(count) - 1;
}

void net_expire_tx(will_wcp_t *w);
void net_refresh_tx(will_wcp_t *w);
void net_flush_budget(will_wcp_t *w,unsigned quota);
bool net_credit_gate(const will_wcp_t *w, unsigned group);
void net_data_headroom(will_wcp_t *w,bool ready);
bool net_credit_defer(will_wcp_t *w, unsigned group);
void net_credit_arm(will_wcp_t *w,uint8_t lane,uint8_t type);
uint64_t net_trace_now_us(will_wcp_t *w);
void net_trace_retry(will_wcp_t *w,const tx_t *tx,unsigned fragment,uint64_t decision_us);
void net_trace_feedback(will_wcp_t *w,const tx_t *tx,uint8_t type,uint64_t received);
/* One stack-only plan held until the actual carrier is accepted by the
 * driver. The primary ticket must commit its own sequence before children. */
typedef struct {
    uint32_t first_sequence;
    uint8_t slots[BUNDLE_CHILDREN], count;
} net_bundle_plan_t;
void net_bundle_commit(will_wcp_t *, peer_t *, const net_bundle_plan_t *);
will_wcp_status_t net_emit_tx(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data, tx_t *tx, net_bundle_plan_t *plan);
static inline will_wcp_status_t net_emit(will_wcp_t *w, peer_t *peer,
                                          will_wcp_header_t *h, const uint8_t *data) {
    return net_emit_tx(w, peer, h, data, NULL, NULL);
}
bool net_tx_expired(const will_wcp_t *, const tx_t *, uint64_t);
bool net_control(will_wcp_t *w, uint8_t dst, uint8_t type, uint64_t target,
                 uint32_t transaction, const uint8_t *data, uint8_t length);
bool net_control_hold(will_wcp_t *, uint8_t dst, uint8_t type, uint64_t target,
                      uint32_t transaction, const uint8_t *data, uint8_t length,
                      uint64_t hold_until);
bool net_piggy_candidate(const will_wcp_t *, const tx_t *);
bool net_piggy_turn(const will_wcp_t *);
bool net_piggy_idle_hold(const will_wcp_t *);
/* BUSY means a selected frame cannot yet use the transport. Keep its
 * scheduling choice until capacity is available; do not refill the radio
 * through a fallback lane. */
typedef enum { NET_SEND_NONE, NET_SEND_PROGRESS, NET_SEND_BUSY } net_send_step_t;
net_send_step_t net_send_control(will_wcp_t *w);
void net_finish(will_wcp_t *w, tx_t *tx, will_wcp_status_t result);
void net_release(will_wcp_t *w, assembly_t *a);
void net_lose_peer(will_wcp_t *w, peer_t *p);
/* Read-only admission/backpressure, shared with the owner deadline query. */
/* Depth includes reserved tickets; reserve increments and net_finish decrements
 * before invoking callbacks. A live non-reserved candidate and total depth=1
 * prove there is no other live/reserved ticket in any lane. */
static inline bool net_single_fast(const will_wcp_t *w) {
    return w->single_fast && w->stats.queue_depth[0]+w->stats.queue_depth[1]+w->stats.queue_depth[2]==1;
}
bool net_tx_admissible(const will_wcp_t *, const tx_t *, unsigned *other_pending);
bool net_tx_multifrag(const will_wcp_t *, const tx_t *);
void net_multifrag_pressure(will_wcp_t *, tx_t *);
int net_replay_result(replay_t *r, uint32_t sequence);
void net_record(replay_t *r, uint32_t sequence, bool accepted);
void net_respond(will_wcp_t *w, const will_wcp_header_t *h, uint8_t type,
                 uint64_t received);
void net_application(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                     const uint8_t *data, bool compact);
void net_handle_reply(will_wcp_t *w, const will_wcp_header_t *h,
                      const uint8_t *data);
void net_sync_clock(will_wcp_t *w, peer_t *p, const will_wcp_header_t *h,
                    const uint8_t *data);
void net_probe(will_wcp_t *, uint64_t now, uint64_t interval);
