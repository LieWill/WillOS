#ifndef WILL_WCP_ESPNOW_H
#define WILL_WCP_ESPNOW_H
#include "esp_now.h"
#include "willos/net/profile.h"

typedef struct {
    uint8_t channel, pmk[16];
    bool custom_rate;
    esp_now_rate_config_t rate;
    bool secure;
    size_t peer_count;
    will_wcp_peer_t peers[WILL_WCP_MAX_NODES - 1];
    will_net_profile_t profile; /* custom_rate overrides both PHY rates. */
    bool coalesced_wake; /* experimental: separate binary event from RX FIFO */
    will_wcp_espnow_phy_policy_t phy_policy; /* zero: resolved profile, default fixed HT20 72.2 Mbps */
} will_wcp_espnow_config_t;
typedef void (*will_wcp_espnow_tick_t)(will_wcp_t *, uint64_t now_ms, void *);
/* ESP-NOW/Wi-Fi STA are exclusively owned by this backend. Configure while
 * stopped. */
will_wcp_transport_t
will_wcp_espnow_transport(const will_wcp_espnow_config_t *);
will_wcp_status_t will_wcp_espnow_peer_set(const will_wcp_peer_t *);
will_wcp_status_t will_wcp_espnow_peer_remove(const uint8_t mac[6]);
bool will_wcp_espnow_peer_get(const uint8_t mac[6], bool *encrypted);
void will_wcp_espnow_wake(void);
/* Optional owner-only runtime A/B policy; transition after draining work.
 * A private binary event does not consume the owner's notification index. */
bool will_wcp_espnow_set_coalesced_wake(bool enabled);
/* Owner only. Change requested selection, never call rate configuration on
 * an in-flight frame. Fixed modes retain lane-specific driver windows.
 * Custom rate cannot be combined with experimental policy selection. */
bool will_wcp_espnow_set_phy_policy(will_wcp_espnow_phy_policy_t policy);
bool will_wcp_espnow_phy_idle(void);
typedef struct {
    uint32_t owner_steps, owner_idle_steps, wake_requests, wake_coalesced;
    uint32_t phy_drain_busy, window_busy, sdk_busy, phy_changes;
    uint32_t can_send_blocked, wake_marker_full, rx_queue_full, rx_pool_empty;
    uint64_t phy_drain_wait_us;
    uint32_t control_on_control, control_on_data, data_on_control, data_on_data;
    uint32_t lease_reused, feedback_on_data, business_p0_on_data, maintenance_on_data;
    uint32_t rate_changes_feedback, rate_changes_business, rate_changes_maintenance, rate_changes_data;
    uint32_t policy_changes, custom_phy_tx;
    /* Aggregate SDK callback metadata only; not matched to WCP tickets or
     * air-interface retry/actual airtime. Unknown includes absent metadata. */
    uint32_t cb_rate6, cb_rate24, cb_rate_other, cb_rate_unknown;
    uint32_t rx_ht40_sgi7, rx_ht20_sgi7;
    uint32_t cb_mcs7_sgi; /* subset of cb_rate_other, width checked separately */
    uint32_t cb_fail6, cb_fail24, cb_fail_other, cb_fail_unknown;
    uint32_t window_busy_lane[3], window_preflight_blocked[3];
    uint32_t window_busy_feedback, window_busy_business, window_busy_maintenance;
    uint32_t window_preflight_feedback, window_preflight_business, window_preflight_maintenance;
    /* Window-blocked wall time from first observed refusal until pending
     * falls below its threshold. Counts the union if thresholds overlap. */
    uint64_t window_blocked_us;
    /* Inter-completion while driver busy (first sample since initial submit),
     * not per-frame latency; RX queue time measured before owner decode. */
    uint32_t callback_gap_samples, callback_gap_us_max;
    uint64_t callback_gap_us_total;
    uint32_t rx_queue_samples, rx_queue_us_max;
    uint64_t rx_queue_us_total;
    uint32_t headroom_enter,headroom_leave,headroom_refused,headroom_credit_released;
    uint64_t headroom_active_us; /* local owner-ready time; includes active interval */
    uint32_t credit_wake_markers_skipped; /* legacy wake token excluded from RX frame budget */
    uint32_t pending; /* instantaneous SDK submission credit, not a delta */
} will_wcp_espnow_diag_t;
/* Counters since backend open. Drain wait measures local software blocked
 * time only; MAC automatic retries and true RF airtime are not observed. */
bool will_wcp_espnow_diag_sample(will_wcp_espnow_diag_t *);
bool will_wcp_espnow_until(will_wcp_t *, will_wcp_espnow_tick_t, void *,
                           uint64_t service_deadline_ms);
bool will_wcp_espnow_step(will_wcp_t *wcp, will_wcp_espnow_tick_t tick,
                          void *ctx);
esp_err_t will_wcp_espnow_next_epoch(uint8_t id, uint64_t *epoch);
#endif
