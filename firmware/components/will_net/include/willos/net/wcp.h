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
    /* Optional fixed-rate credit readiness check, before encode/HMAC. A
     * denial must be temporary, with the same wakeup as a send BUSY. */
    bool (*can_send_lane)(void *ctx, uint8_t lane, uint8_t type);
    /* True only while credit is unavailable and an in-flight completion
     * (or bounded transport watchdog) is guaranteed to wake the owner.
     * lane=UINT8_MAX queries the generic max-window limit. No counters
     * or other side effects; unavailable/failed/unknown transport -> false. */
    bool (*credit_waiting)(void *ctx, uint8_t lane, uint8_t type);
    /* Optional shared local monotonic microsecond time, for diagnostics only. */
    uint64_t (*now_us)(void *ctx);
    /* Optional monotonic clock in the same domain as advance, for expiry. */
    uint64_t (*deadline_now_ms)(void *ctx);
    /* Optional fixed-PHY dynamic data admission cap. Owner only.
     * ready=false restores ordinary windows; true reserves control headroom.
     * Return false on unsupported/inactive transport; no new async work. */
    bool (*set_data_headroom)(void *ctx,bool ready);
    /* Positive, side-effect-free control-credit readiness, unknown=false. */
    bool (*control_credit_ready)(void *ctx);
} will_wcp_transport_t;

typedef enum { WILL_TIME_SYNC_LEGACY = 0, WILL_TIME_SYNC_CONSUMER_ONLY } will_time_sync_policy_t;
typedef enum {
    WILL_WCP_MULTIFRAG_INTERLEAVE = 0,
    WILL_WCP_MULTIFRAG_BURST,
    WILL_WCP_MULTIFRAG_ADAPTIVE,
    WILL_WCP_MULTIFRAG_BIDI
} will_wcp_multifrag_policy_t;

typedef struct {
    uint8_t local_id, time_reference, slot_count;
    will_wcp_role_t role;
    uint64_t epoch;
    uint16_t frame_limit, heartbeat_ms, retry_ms, slot_ms;
    bool secure, timeslots;
    /* Experimental local P0 age guard, 0 keeps the existing 4:2:1 schedule. */
    uint16_t control_guard_ms;
    /* Optional initial compact burst feedback margin, 0 retains v8 pacing.
     * Valid only for adaptive reliable 2..6 fragment messages. */
    uint16_t compact_feedback_grace_ms;
    /* Independent adaptive multi-fragment timing. Off retains v8.
     * A started ticket keeps its selected policy through completion. */
    bool multi_rto;
    /* Explicit transport capability request. The deployment entry point
     * selects the fixed HT20 72.2 Mbps production default; generic/legacy callers zero
     * initialize this field and retain their prior polling behavior. */
    bool credit_wait;
    /* Opt-in; authenticated compact peers negotiate support at JOIN.
     * At most 2ms hold for a newly accepted CODE_DATA terminal ACK. */
    bool piggyback;
    /* Negotiated opportunistic ACK/NACK/WINDOW multiplexing. */
    bool control_mux;
    /* Negotiated independent short-ticket bundling, no intentional hold. */
    bool control_bundle;
    /* Optional negotiated P2P terminal receipt ACK; zero keeps explicit ACK. */
    bool p2p_taken_ack;
    /* Opt-in: negotiate two independent reassemblies per authenticated
     * compact peer, while sharing the existing fragment credit window. */
    bool multi_fragment;
    /* Local scheduling policy. Zero keeps the original interleaving candidate.
     * BURST overlaps only after the older transfer's fresh burst is submitted.
     * ADAPTIVE additionally requires available whole-burst credit and no
     * recent receiver backpressure/loss or ready same-peer short P0. */
    uint8_t multifrag_policy;
    size_t peer_count;
    will_wcp_peer_t peers[WILL_WCP_MAX_NODES - 1];
    will_wcp_transport_t transport;
    /* Local policy only; zero preserves the active clock compatibility contract. */
    will_time_sync_policy_t time_sync_policy;
    bool clock_consumer;
} will_wcp_config_t;
typedef struct {
    bool online, clock_valid, compact, piggyback, control_mux, control_bundle;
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
    /* P2P-only: suppressed request ACK at responder; matching reply
     * completed outstanding ACQUIRE at requester. Retransmits don't recount. */
    uint64_t p2p_implicit_ack_tx, p2p_implicit_ack_rx;
    /* Fresh terminal ACK suppressed after submitted receipt; actual pending
     * matching TRANSFER completed at source via received receipt. */
    uint64_t p2p_taken_ack_tx, p2p_taken_ack_rx;
    /* Newly attached queue entries, retransmitted attachments, validated RX,
     * and held entries ultimately sent independently. Each new attachment
     * replaces one queued control frame (possibly already an ACK batch). */
    uint64_t piggyback_tx, piggyback_reused, piggyback_rx, piggyback_fallback;
    uint64_t piggyback_ack_items, piggyback_window_items;
    uint64_t mux_control_tx, mux_tail_tx, mux_rx, mux_items_tx, mux_items_rx;
    /* Physical carriers and independently authenticated logical children. */
    uint64_t bundle_tx, bundle_tail_tx, bundle_rx, bundle_items_tx, bundle_items_rx;
    /* Successful selected and negotiated fragmented tails only. */
    uint64_t tail_trials, tail_no_room, tail_no_candidate, tail_guarded, tail_packed;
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
    /* Successfully switched to another still-outstanding fragment ticket;
     * peer peak measures actual occupied RX slots from one authenticated peer. */
    uint64_t multifrag_interleaves;
    uint64_t qos_short_boosts,qos_peer_switches,qos_fresh_deferred;
    uint64_t single_fast_admit,single_fast_bundle_skip; /* successful submits only */
    uint64_t multifrag_overlap_starts, multifrag_pressure_events;
    uint64_t multifrag_bidi_defers; /* unique prospective second tickets deferred */
    uint8_t multifrag_peer_peak;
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

/* Owner only. Secure single-frame broadcast to currently online peers.
 * PAGE_LEASE and P2P_TAKEN only; best effort, no WCP retransmission.
 * The common header and payload plus recipient id and receiver boot epoch
 * are authenticated with each existing pair key. Each peer costs 17 bytes. */
will_wcp_status_t will_wcp_broadcast(will_wcp_t *, will_wcp_type_t, uint32_t, const void *, size_t);
/* Suppress standalone online heartbeats and transport liveness expiry;
 * explicit clock consumers and timeslots retain clock maintenance. */
void will_wcp_page_mode(will_wcp_t *, bool);
/* Most recent fresh valid peer input, authenticated in secure mode, in ms. */
bool will_wcp_last_rx(const will_wcp_t *, uint8_t, uint64_t *);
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
/* Same authenticated compact session negotiated immediate P2P reply ACK. */
bool will_wcp_peer_p2p_ack(const will_wcp_t *, uint8_t peer);
bool will_wcp_peer_multifrag(const will_wcp_t *, uint8_t peer);
/* Owner-only send policy; requires capability at create, and no outstanding
 * fragmented tickets while changing. The receiver keeps the negotiated cap. */
bool will_wcp_set_multi_fragment(will_wcp_t *, bool enabled);
/* Owner only; skip proven empty peer scans, never change credit or wire policy. */
bool will_wcp_set_single_fast(will_wcp_t *, bool enabled);
/* Local owner-only experiments, default disabled. Headroom requires positive
 * backend capability + credit waiting; no wire or peer capability changes. */
bool will_wcp_set_data_headroom(will_wcp_t *,bool enabled);
/* Local narrowing of enabled headroom to eligible SYNC_OP/RESULT only.
 * Default false retains the original all-ready-control candidate. */
bool will_wcp_set_headroom_business_only(will_wcp_t *,bool enabled);
bool will_wcp_set_peer_fairness(will_wcp_t *,bool enabled);
bool will_wcp_control_credit_ready(const will_wcp_t *);
/* No eligible foreground control, and actual positive control credit. */
bool will_wcp_background_control_ready(const will_wcp_t *);
/* Optional owner-only safe RX boundary hook. Not called in network callbacks,
 * ISR, or while a received packet is still borrowed. */
bool will_wcp_set_rx_ready_hook(will_wcp_t *,bool (*pending)(void *),
                                void (*notify)(void *),void *ctx);
bool will_wcp_set_multifrag_policy(will_wcp_t *, will_wcp_multifrag_policy_t);
/* Remaining clean completions (0..2) before Adaptive allows another
 * overlapping admission; zero for a peer without the negotiated capability. */
uint8_t will_wcp_multifrag_backoff(const will_wcp_t *, uint8_t peer);
/* Owner-only local receive policy. Both peers must have enabled the JOIN
 * capability in their creation config. Toggling policy does not renegotiate. */
void will_wcp_set_taken_ack(will_wcp_t *, bool enabled);
bool will_wcp_peer_taken_ack(const will_wcp_t *, uint8_t peer);
bool will_wcp_taken_ack_enabled(const will_wcp_t *, uint8_t peer);
/* TRANSFER handler only, after full verification, ownership publication
 * and successful submission of the matching TAKEN receipt. */
void will_wcp_taken_submitted(will_wcp_t *);
/* Only after business validation of an authenticated matching TAKEN.
 * Retire the exact TRANSFER or TAKEN_QUERY ticket: OK after all fragments
 * were sent, otherwise CANCELLED (valid receipt of an earlier attempt).
 * False leaves a non-matching ticket untouched. Completion is synchronous. */
bool will_wcp_retire_taken(will_wcp_t *, uint32_t ticket,
    const will_wcp_message_t *receipt);
/* Owner-only observation; tickets never borrow caller slot storage. */
bool will_wcp_ticket_pending(const will_wcp_t *, uint32_t ticket);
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
/* Owner only; same local monotonic clock as transport.now_us. Timestamp
 * attaches only to validated, exactly matched ACK/WINDOW feedback. */
void will_wcp_receive_observed(will_wcp_t *,const uint8_t mac[6],
                               const uint8_t *data,size_t length,
                               uint64_t enqueue_us,uint64_t dispatch_us);
void will_wcp_link_stats(will_wcp_t *wcp, uint32_t ok, uint32_t failed,
                         uint32_t dropped);
bool will_wcp_node_status(const will_wcp_t *wcp, uint8_t id,
                          will_wcp_node_status_t *out);
void will_wcp_stats(const will_wcp_t *wcp, will_wcp_stats_t *out);
/* Optional owner-only measurement. Caller provides zeroed, task-accessible
 * storage and keeps it alive while attached (NULL detaches). Counts are
 * modulo 2^32. tx counts successfully submitted WCP frames; rx counts
 * validated addressed WCP frames, not MAC airtime/retries. The arrays and
 * counters are intentionally not resident in the production WCP object. */
typedef struct {
    uint32_t tx[WILL_WCP_TYPE_COUNT], rx[WILL_WCP_TYPE_COUNT];
    uint32_t ack_items, window_items, time_requests, time_replies;
    uint32_t new_fragments, retried_fragments, fast_fragments;
    uint32_t submit_busy, control_full;
    uint32_t preflight_blocked[3], preflight_control_blocked;
    uint32_t credit_wait_armed, credit_wait_suppressed, credit_wait_released;
    uint32_t credit_wait_lane_armed[2], credit_wait_lane_suppressed[2], credit_wait_lane_released[2];
    uint64_t credit_wait_ms[2]; /* owner-observed intervals, control / data */
    /* Validated matched feedback, one observation/item. Ordered means a
     * previously successful retry decision for the same live ticket and
     * acknowledged fragment can be correlated. Late is strict local order
     * enqueue < retry decision < owner dispatch. No RF-loss inference. */
    uint32_t feedback_observed, feedback_retry_ordered;
    uint32_t feedback_due_before_dispatch, feedback_due_retry_avoided;
    uint32_t feedback_retry_late_ack, feedback_retry_late_window, feedback_retry_ambiguous;
    uint32_t feedback_dispatch_us_total, feedback_dispatch_us_max;
    /* Latest successful retry per transaction slot. Private caller-owned
     * scratch; zero ticket means invalid. No per-ticket serial output. */
    uint64_t retry_event_us[24];
    uint32_t retry_event_ticket[24];
    uint8_t retry_event_fragment[24];
    /* Successful retry submissions (single/multi disjoint); fast vs
     * timer-triggered disjoint. Full-sent means terminal status unknown,
     * not proven lost ACK. Progress/no-progress partition multi retries. */
    uint32_t retry_single, retry_multi, retry_fast;
    uint32_t retry_deadline_single, retry_deadline_multi;
    uint32_t retry_multi_full_sent, retry_multi_progress, retry_multi_no_progress;
    uint32_t retry_submit_error;
    uint32_t retry_late_ms_total, retry_late_ms_max;
    uint32_t retry_rto_ms_total, retry_rto_ms_max;
    /* Additional initial-fragment timer budget actually offered after the
     * ordinary timer cap and transaction deadline are respected. */
    uint32_t feedback_grace_applied, feedback_grace_ms_total;
    /* Only un-retransmitted single-frame terminal ACK observations train
     * the estimator. Hist bins <=10/20/40/80/160, then >160 ms. */
    uint32_t rtt_samples, rtt_sample_ms_total, rtt_sample_ms_max, rtt_sample_hist[6];
    uint32_t rto_sample_ms_total, rto_sample_ms_max;
    /* Replay duplicates includes old/rejected replay window results.
     * Assembly duplicates are still-in-progress identical fragments. */
    uint32_t rx_fragment_fresh, rx_fragment_duplicate, rx_replay_duplicate;
    uint32_t rx_complete_messages, rx_assembly_busy;
    uint32_t feedback_generated_ack, feedback_generated_window, feedback_generated_nack;
    uint32_t feedback_enqueue_failed;
    /* Earliest represented feedback generation -> submitted frame.
     * Control slot stamps are optional caller-owned, not per-node RAM. */
    uint32_t feedback_ack_sent, feedback_ack_wait_ms_total, feedback_ack_wait_ms_max;
    uint32_t feedback_window_sent, feedback_window_wait_ms_total, feedback_window_wait_ms_max;
    uint32_t control_stamp_valid, control_enqueued_ms[16];
    /* Successful feedback overtakes / fairness turns; receive WINDOW
     * generation classified by deadline reason (not actual radio sends). */
    uint32_t feedback_priority_overtakes, feedback_priority_fairness;
    uint32_t feedback_gap_reports, feedback_quiet_reports, feedback_progress_reports;
    /* Multi-fragment estimator classes: 2..3, 4..6, >6 fragments.
     * Count/sum/max reflect accepted unambiguous samples, window vs terminal
     * disjoint; Karn and ambiguity skips are not additional sample counts. */
    uint32_t multi_rtt_samples[3], multi_rtt_ms_total[3], multi_rtt_ms_max[3];
    uint32_t multi_rto_ms_total[3], multi_rto_ms_max[3];
    uint32_t multi_karn_skips[3], multi_ambiguous_skips[3], multi_out_of_range[3];
    uint32_t multi_window_samples[3], multi_terminal_samples[3], multi_rto_backoffs[3];
    uint32_t multi_probe_sent, multi_probe_deferred, multi_probe_feedback;
} will_wcp_trace_t;
bool will_wcp_trace_attach(will_wcp_t *, will_wcp_trace_t *);
/* Owner only; no change to ticket lifetime, authentication or membership.
 * Previously queued TIME is permitted to drain during a policy transition. */
bool will_wcp_set_time_sync(will_wcp_t *, will_time_sync_policy_t, bool consumer);
bool will_wcp_set_control_guard(will_wcp_t *, uint16_t age_ms);
/* Owner-only, default off. Feedback may pass ordinary TIME/HEARTBEAT
 * within a bounded budget; protected control barriers retain FIFO order.
 * Adaptive secure compact receive uses bounded progress/gap feedback. */
bool will_wcp_set_feedback_priority(will_wcp_t *, bool enabled);
/* Outbound policy only; negotiated receive remains enabled. Owner task. */
bool will_wcp_set_control_mux(will_wcp_t *, bool enabled);
/* Owner-only outbound switch, negotiated receive remains enabled. */
bool will_wcp_set_control_bundle(will_wcp_t *, bool enabled);
/* Optional owner-only pre-encode window check. Does not change lane ordering,
 * credit limits, peer rate, retry budget, or packet validity. */
bool will_wcp_set_lane_preflight(will_wcp_t *, bool enabled);
/* Owner-only. Skip repeated selected-lane admission work until the
 * transport observes real credit return; actual deadlines never change. */
bool will_wcp_set_credit_wait(will_wcp_t *, bool enabled);
/* Owner-only. Change applies to subsequently sent initial compact fragments,
 * not to existing deadlines or to the learned RTT estimator. 0 disables. */
bool will_wcp_set_feedback_grace(will_wcp_t *, uint16_t ms);
/* Owner-only. Does not alter existing ticket deadlines or reset estimates.
 * The optional static compact feedback margin is not added to multi-RTO. */
bool will_wcp_set_multi_rto(will_wcp_t *, bool enabled);
/* Local experiment: 0 unchanged; 20..100ms floor for adaptive bulk RTO. */
bool will_wcp_set_bulk_rto_floor(will_wcp_t *, uint16_t ms);
/* Current class estimate (or conservative initial value), 0 for invalid
 * peer/count or fixed retry policy. No side effects, owner-only. */
uint16_t will_wcp_multi_rto(const will_wcp_t *, uint8_t peer, unsigned fragments);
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
