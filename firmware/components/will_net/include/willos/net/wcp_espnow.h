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
bool will_wcp_espnow_until(will_wcp_t *, will_wcp_espnow_tick_t, void *,
                           uint64_t service_deadline_ms);
bool will_wcp_espnow_step(will_wcp_t *wcp, will_wcp_espnow_tick_t tick,
                          void *ctx);
esp_err_t will_wcp_espnow_next_epoch(uint8_t id, uint64_t *epoch);
#endif
