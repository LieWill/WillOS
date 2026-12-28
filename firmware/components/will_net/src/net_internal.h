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
    ATTEMPTS = 4
};
typedef struct {
    uint32_t high;
    uint64_t seen, accepted;
} replay_t;
typedef struct {
    will_wcp_peer_t config;
    will_wcp_node_status_t status;
    uint8_t key[32];
    uint32_t srtt8, variance4;
    uint16_t rto;
    uint64_t last_activity_tx;
    uint32_t challenge, sequence[3], heartbeat_rx;
    uint32_t cancelled_sequence;
    uint8_t cancelled_lane;
    uint64_t next_probe, time_sent, clock_sample;
    replay_t replay[3];
} peer_t;
typedef struct {
    uint8_t dst, type, priority, count;
    bool reliable, reserved;
    uint64_t expires;
    uint16_t stride, length;
    uint32_t ticket, sequence, transaction;
    uint64_t enqueued, first_sent, sent, acknowledged;
    uint64_t fast, busy_until;
    uint64_t deadline[64];
    uint8_t attempts[64];
    uint8_t *data;
    uint8_t local[256];
    will_wcp_complete_t done;
    void *ctx;
} tx_t;
typedef struct {
    uint8_t dst, type, length;
    uint32_t sequence, transaction;
    uint64_t target;
    uint8_t data[25];
} control_t;
typedef struct {
    will_wcp_header_t header;
    uint64_t received, updated, report_due;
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
    will_wcp_config_t config;
    will_wcp_stats_t stats;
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
    uint8_t guard_cooldown;
    uint32_t rtt[128];
    size_t frame_limit, large, control_cursor;
    bool implicit_ack, adaptive, running, stopping, started_before;
};

static inline uint64_t bit(unsigned index) { return UINT64_C(1) << index; }

static inline uint64_t full(unsigned count) {
    return count == 64 ? UINT64_MAX : bit(count) - 1;
}

will_wcp_status_t net_emit(will_wcp_t *w, peer_t *peer, will_wcp_header_t *h,
                           const uint8_t *data);
bool net_control(will_wcp_t *w, uint8_t dst, uint8_t type, uint64_t target,
                 uint32_t transaction, const uint8_t *data, uint8_t length);
/* BUSY means a selected frame cannot yet use the transport. Keep its
 * scheduling choice until capacity is available; do not refill the radio
 * through a fallback lane. */
typedef enum { NET_SEND_NONE, NET_SEND_PROGRESS, NET_SEND_BUSY } net_send_step_t;
net_send_step_t net_send_control(will_wcp_t *w);
void net_finish(will_wcp_t *w, tx_t *tx, will_wcp_status_t result);
void net_release(will_wcp_t *w, assembly_t *a);
void net_lose_peer(will_wcp_t *w, peer_t *p);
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
