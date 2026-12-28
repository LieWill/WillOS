#ifndef WILL_WCP_H
#define WILL_WCP_H
#include "willos/protocol/wcp_wire.h"

typedef struct will_wcp will_wcp_t;
typedef enum {
    WILL_WCP_OK,
    WILL_WCP_INVALID,
    WILL_WCP_BUSY,
    WILL_WCP_OFFLINE,
    WILL_WCP_TIMEOUT,
    WILL_WCP_REJECTED,
    WILL_WCP_CANCELLED,
    WILL_WCP_IO,
    WILL_WCP_NOT_FOUND
} will_wcp_status_t;
typedef enum { WILL_WCP_P0, WILL_WCP_P1, WILL_WCP_P2 } will_wcp_priority_t;
typedef enum {
    WILL_WCP_ROLE_WORKER,
    WILL_WCP_ROLE_COORDINATOR
} will_wcp_role_t;
typedef struct {
    uint8_t id, mac[6], lmk[16];
    will_wcp_role_t role;
    bool encrypted;
} will_wcp_peer_t;

/* send consumes the supplied frame before returning. The backend returns BUSY
 * for temporary backpressure. close must quiesce callbacks before returning. */
typedef struct {
    will_wcp_status_t (*open)(void *ctx, size_t *frame_limit);
    void (*close)(void *ctx);
    will_wcp_status_t (*send)(void *ctx, const uint8_t mac[6],
                              const uint8_t *data, size_t length);
    bool (*hmac)(void *ctx, const uint8_t *key, size_t key_length,
                 const uint8_t *data, size_t length, uint8_t digest[32]);
    void *ctx;
    bool (*can_send)(void *ctx);
} will_wcp_transport_t;

typedef struct {
    uint8_t local_id, time_reference, slot_count;
    will_wcp_role_t role;
    uint64_t epoch;
    uint16_t frame_limit, heartbeat_ms, retry_ms, slot_ms;
    bool secure, timeslots;
    /* Experimental local P0 age guard, 0 keeps the existing 4:2:1 schedule. */
    uint16_t control_guard_ms;
    size_t peer_count;
    will_wcp_peer_t peers[WILL_WCP_MAX_NODES - 1];
    will_wcp_transport_t transport;
} will_wcp_config_t;
typedef struct {
    bool online, clock_valid, compact;
    uint16_t frame_limit, rto_ms;
    will_wcp_role_t role;
    uint64_t epoch, seen_ms;
    int64_t offset_ms;
    int32_t drift_ppm;
} will_wcp_node_status_t;
typedef struct {
    uint64_t tx_frames, rx_frames, tx_bytes, rx_bytes, invalid, auth_failed,
        duplicates;
    uint64_t fast_retries, compact_tx, compact_rx, windows_merged, acks_merged, fragment_acks;
    /* fragment_retries and fast_retries are overlapping subsets of retries.
     * busy_windows counts received backpressure notices, not retry attempts. */
    uint64_t fragment_retries, busy_windows, control_boosts; /* extra P0 send attempts */
    uint64_t retries, timeouts, rejected, tx_errors, mac_ok, mac_failed,
        rx_dropped;
    uint64_t reassembly_expired, slot_deferred, queue_wait_ms[3],
        queue_dropped[3];
    uint64_t queue_max_wait_ms[3], rtt_total_ms, rtt_count, rtt_max_ms;
    uint32_t queue_depth[3], queue_peak[3], reassembly_used, reassembly_peak;
    uint32_t rtt_p50_ms, rtt_p95_ms, rtt_p99_ms;
} will_wcp_stats_t;
typedef struct {
    uint8_t peer;
    will_wcp_type_t type;
    uint32_t transaction;
    const uint8_t *data;
    size_t length;
} will_wcp_message_t;
typedef bool (*will_wcp_handler_t)(will_wcp_t *, const will_wcp_message_t *,
                                   void *);
typedef void (*will_wcp_complete_t)(will_wcp_status_t, void *);
typedef struct {
    will_wcp_priority_t priority;
    bool reliable;
    uint32_t transaction;
} will_wcp_options_t;

/* Each instance has one owner thread/task. Callbacks run inline on that owner.
 * Handlers may enqueue responses. Their input expires on return. Lifecycle,
 * handler registration and driving the loop may not be called from callbacks.
 */
will_wcp_t *will_wcp_create(const will_wcp_config_t *config);
will_wcp_status_t will_wcp_start(will_wcp_t *wcp);
void will_wcp_stop(will_wcp_t *wcp);
void will_wcp_destroy(will_wcp_t *wcp);
bool will_wcp_register(will_wcp_t *wcp, will_wcp_type_t type,
                       will_wcp_handler_t fn, void *ctx);
typedef struct {
    uint16_t frame_limit, payload_stride, single_payload, max_message;
    uint8_t fragment_window;
    bool secure, compact;
} will_wcp_peer_limits_t;

typedef struct {
    will_wcp_t *instance;
    uint32_t token;
} will_wcp_reservation_t;

bool will_wcp_peer_limits(const will_wcp_t *, uint8_t, will_wcp_peer_limits_t *);
/* Owner task only. Fill before submit. A failed submit retains the reservation
 * until release, disconnect, stop or expiry. expires is absolute ms, 0 disables. */
will_wcp_status_t will_wcp_tx_reserve(will_wcp_t *, uint8_t, will_wcp_type_t,
    size_t, const will_wcp_options_t *, uint64_t expires,
    will_wcp_reservation_t *, uint8_t **);
will_wcp_status_t will_wcp_tx_submit(will_wcp_reservation_t, will_wcp_complete_t,
    void *, uint32_t *);
void will_wcp_tx_release(will_wcp_reservation_t);

will_wcp_status_t will_wcp_send(will_wcp_t *wcp, uint8_t dst,
                                will_wcp_type_t type, const void *data,
                                size_t length,
                                const will_wcp_options_t *options,
                                will_wcp_complete_t done, void *ctx,
                                uint32_t *ticket);
/* Copy a header and payload into one queued message without a temporary buffer.
 */
will_wcp_status_t
will_wcp_send_prefixed(will_wcp_t *w, uint8_t dst, will_wcp_type_t type,
                       const void *prefix, size_t prefix_size, const void *data,
                       size_t data_size, const will_wcp_options_t *options,
                       will_wcp_complete_t done, void *ctx, uint32_t *ticket);
/* The queued message expires at the absolute monotonic time in ms.
 * Zero uses the default transport lifetime. */
will_wcp_status_t
will_wcp_send_prefixed_until(will_wcp_t *w, uint8_t dst, will_wcp_type_t type,
                             const void *prefix, size_t prefix_size,
                             const void *data, size_t data_size,
                             const will_wcp_options_t *options, uint64_t expires,
                             will_wcp_complete_t done, void *ctx, uint32_t *ticket);
/* Handler only, after queuing an immediate reliable response. Fragmented
 * responses may suppress a single-frame request ACK only for authenticated
 * compact typed RPC/fetch replies. Typed initiators must not reuse request
 * transaction IDs within the same peer/boot session. */
void will_wcp_response_queued(will_wcp_t *);
/* Complete a request only after validating its matching RPC response. */
bool will_wcp_confirm(will_wcp_t *, uint32_t ticket);
bool will_wcp_cancel(will_wcp_t *wcp, uint32_t ticket);
/* Adapters can advance time, deliver input and update services, then flush.
 * Poll performs both phases for standalone transport use. */
void will_wcp_advance(will_wcp_t *wcp, uint64_t now_ms);
void will_wcp_flush(will_wcp_t *wcp);
void will_wcp_poll(will_wcp_t *wcp, uint64_t now_ms);
uint64_t will_wcp_next_deadline(const will_wcp_t *);
/* Latest monotonic time supplied to advance or poll, in ms. Zero before
 * the first advance or for a null instance. */
uint64_t will_wcp_now_ms(const will_wcp_t *wcp);
/* Services and WCP share a monotonic clock. Receive handlers can run
 * after transport polling but before the next service poll. */
static inline uint64_t will_wcp_service_now_ms(const will_wcp_t *wcp,
                                               uint64_t service_ms) {
    uint64_t transport_ms = will_wcp_now_ms(wcp);
    return transport_ms > service_ms ? transport_ms : service_ms;
}
void will_wcp_receive(will_wcp_t *wcp, const uint8_t mac[6],
                      const uint8_t *data, size_t length);
void will_wcp_link_stats(will_wcp_t *wcp, uint32_t ok, uint32_t failed,
                         uint32_t dropped);
bool will_wcp_node_status(const will_wcp_t *wcp, uint8_t id,
                          will_wcp_node_status_t *out);
void will_wcp_stats(const will_wcp_t *wcp, will_wcp_stats_t *out);
/* Owner-only pressure snapshot. Oldest wait is for unsent P0 application
 * messages, not an RF RTT or control-frame latency. No allocation/side effects. */
typedef struct {
    uint64_t oldest_p0_ms;
    uint8_t control_queued, lane_depth[3], tx_free, large_free, rx_free;
    bool running;
} will_wcp_pressure_t;
bool will_wcp_pressure_sample(const will_wcp_t *, will_wcp_pressure_t *);
size_t will_wcp_frame_limit(const will_wcp_t *wcp);
uint8_t will_wcp_local_id(const will_wcp_t *wcp);
uint64_t will_wcp_epoch(const will_wcp_t *wcp);
bool will_wcp_secure(const will_wcp_t *wcp);
/* Owner-task event counter. Compare for changes, allowing wraparound. */
uint32_t will_wcp_progress(const will_wcp_t *w);
#endif
