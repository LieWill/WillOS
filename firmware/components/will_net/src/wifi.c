#include "willos/short_trace.h"
#include "willos/flow_trace.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "willos/idf_crypto.h"
#include "net_internal.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "willos/port/flash_gate.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/kernel/deadline.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RX_WAKE = UINT8_MAX, FEEDBACK_LEASE_US = 8000 };

typedef struct {
    uint8_t source[6];
    uint16_t length;
    uint32_t queued_us;
#if defined(WILL_SHORT_TRACE) || defined(WILL_FLOW_TRACE)
    uint32_t entered_us;
#endif
    uint8_t data[WILL_WCP_MAX_FRAME];
} rx_item_t;
static struct {
    QueueHandle_t rx, free_slots;
    SemaphoreHandle_t event;
    bool coalesced_wake, credit_event;
    bool headroom,headroom_waiting;
    int64_t headroom_since_us;
    will_wcp_espnow_diag_t diag;
    int64_t drain_started_us, window_started_us;
    unsigned window_wait_limit;
    rx_item_t *pool;
    unsigned callbacks;
    /* Paired peers and PMK belong to the driver's initialization input;
     * retain only the fields consulted after open. */
    struct {
        esp_now_rate_config_t rate;
        uint8_t channel;
        bool custom_rate, secure;
    } config;
    will_net_profile_t profile;
    will_wcp_espnow_phy_policy_t phy_policy;
    /* Owner-established only by fresh data submissions; aggregate MAC
     * failure invalidates all leases because callbacks aren't ticket-specific. */
    int64_t last_data_us[WILL_WCP_MAX_NODES + 1];
    will_net_phy_t applied[WILL_WCP_MAX_NODES + 1];
    uint8_t peer_mac[WILL_WCP_MAX_NODES + 1][6];
    bool active, wifi, started, now, fault;
    /* Completion callbacks report aggregate MAC status only. Credits are
     * interchangeable even if the driver completes frames out of order. */
    unsigned pending;
    int64_t inflight_us;
    uint32_t sent_ok, sent_failed, dropped;
    uint8_t local[6];
} backend;
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;

/* Callback holds a lifetime reference, so the queue/event cannot be
 * destroyed between selecting the wake target and signalling it. */
static void notify_owner(bool packet_queued) {
    portENTER_CRITICAL(&state_lock);
    const bool coalesced = backend.coalesced_wake || backend.credit_event;
    SemaphoreHandle_t event = backend.event;
    QueueHandle_t rx = backend.rx;
    ++backend.diag.wake_requests;
    portEXIT_CRITICAL(&state_lock);
    if (coalesced && event) {
        if (xSemaphoreGive(event) != pdTRUE) {
            portENTER_CRITICAL(&state_lock);
            ++backend.diag.wake_coalesced;
            portEXIT_CRITICAL(&state_lock);
        }
    } else if (!packet_queued && rx) {
        uint8_t wake = RX_WAKE;
        if (xQueueSend(rx, &wake, 0) != pdTRUE) {
            portENTER_CRITICAL(&state_lock);
            ++backend.diag.wake_marker_full;
            portEXIT_CRITICAL(&state_lock);
        }
    }
    /* A callback may have selected a wake path just before the owner
     * switched modes. Bridge that transition after publishing the work. */
    portENTER_CRITICAL(&state_lock);
    bool current = backend.coalesced_wake || backend.credit_event;
    event = backend.event;
    portEXIT_CRITICAL(&state_lock);
    if (current != coalesced) {
        if (current && event) xSemaphoreGive(event);
        else if (!packet_queued && rx) {
            uint8_t marker = RX_WAKE;
            xQueueSend(rx, &marker, 0);
        }
    }
}

static void receive_cb(const esp_now_recv_info_t *info, const uint8_t *data,
                       int length) {
#ifdef WILL_SHORT_TRACE
    uint32_t entered=will_st_time();
#elif defined(WILL_FLOW_TRACE)
    uint32_t entered=will_ft_enabled()?will_ft_time():0;
#endif
    if (!info || !info->src_addr || !info->des_addr || !data || length <= 0 ||
        length > WILL_WCP_MAX_FRAME)
        return;
    portENTER_CRITICAL(&state_lock);
    bool active = backend.active;
    if (active) {
        ++backend.callbacks;
#if CONFIG_IDF_TARGET_ESP32C61
        // HT-SIG: MCS7 and short GI; CBW distinguishes HT20 from HT40.
        // Check actual received frames, not only the requested configuration.
        if (info->rx_ctrl && info->rx_ctrl->cur_bb_format == RX_BB_FORMAT_HT) {
            uint32_t sig = info->rx_ctrl->he_siga1 & 0x800000ffu;
            if (sig == 0x80000087u)
                ++backend.diag.rx_ht40_sgi7;
            else if (sig == 0x80000007u &&
                     info->rx_ctrl->channel == backend.config.channel &&
                     info->rx_ctrl->second == 0)
                ++backend.diag.rx_ht20_sgi7;
        }
#endif
    }
    portEXIT_CRITICAL(&state_lock);
    if (!active)
        return;
    bool dropped = false, pool_empty = false, fifo_full = false;
    uint8_t index;
    static const uint8_t broadcast[6]={255,255,255,255,255,255};
    /* Only WB is admissible on group RX. Verify MAC, epochs and tag on the owner. */
    bool group=length>=24 && data[0]=='W' && data[1]=='B' && data[2]==1 &&
               !memcmp(info->des_addr,broadcast,6);
    if (group || !memcmp(info->des_addr, backend.local, 6)) {
        if (xQueueReceive(backend.free_slots, &index, 0) != pdTRUE) {
            dropped = pool_empty = true;
        } else {
            rx_item_t *item = &backend.pool[index];
            memcpy(item->source, info->src_addr, 6);
            item->length = length;
#if defined(WILL_SHORT_TRACE) || defined(WILL_FLOW_TRACE)
            item->entered_us=entered;
#endif
            item->queued_us = (uint32_t)esp_timer_get_time();
            memcpy(item->data, data, length);
            if (xQueueSend(backend.rx, &index, 0) != pdTRUE) {
                xQueueSend(backend.free_slots, &index, 0);
                dropped = fifo_full = true;
            } else notify_owner(true);
        }
    }
    portENTER_CRITICAL(&state_lock);
    backend.dropped += dropped;
    backend.diag.rx_pool_empty += pool_empty;
    backend.diag.rx_queue_full += fifo_full;
    --backend.callbacks;
    portEXIT_CRITICAL(&state_lock);
}

/* Called under state_lock after a credit is returned. */
static void finish_window_wait(int64_t now) {
    if (backend.window_started_us && backend.pending < backend.window_wait_limit) {
        backend.diag.window_blocked_us += now - backend.window_started_us;
        backend.window_started_us = 0;
        backend.window_wait_limit = 0;
    }
}

static void send_cb(const esp_now_send_info_t *info,
                    esp_now_send_status_t status) {
    portENTER_CRITICAL(&state_lock);
    if (backend.active && backend.pending) {
        const int64_t now = esp_timer_get_time();
#ifdef WILL_FLOW_TRACE
        unsigned flow_pending=backend.pending;
#endif
        WSTAT(WST_TXCB,0,backend.pending,status,(uint32_t)now);
#ifdef WILL_SHORT_TRACE
        /* Optional SDK hint. The callback may not expose an original payload.
         * Never assume FIFO. Corroborate an observed compact header offline
         * with an actual live submission/peer/type/seq/transaction. */
        if(info && info->data && info->data_len>=12){
            const uint8_t*d=info->data;
            for(unsigned i=0;i+12<=info->data_len && i<120;i++){
                if(d[i]!=WILL_WCP_SHORT || !(d[i+2]&WILL_WCP_AUTH))continue;
                unsigned typ=d[i+1];
                if(typ!=WILL_WCP_MEM_FETCH && typ!=WILL_WCP_MEM_FETCH_RESULT && typ!=WILL_WCP_ECHO && typ!=WILL_WCP_ECHO_REPLY) continue;
                if(d[i+3]!=0x12 && d[i+3]!=0x21)continue;
                WSTAT(WST_CB_FRAME,typ,will_wcp_read_le(d+i+8,4),will_wcp_read_le(d+i+4,4),(uint32_t)now);break;
            }
        }
#endif
        if (backend.inflight_us && now >= backend.inflight_us) {
            uint64_t gap = (uint64_t)(now - backend.inflight_us);
            ++backend.diag.callback_gap_samples;
            backend.diag.callback_gap_us_total += gap;
            if (gap > backend.diag.callback_gap_us_max)
                backend.diag.callback_gap_us_max = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
        }
        backend.inflight_us = --backend.pending ? now : 0;
        if(backend.headroom_waiting &&
           backend.pending < will_net_credit_limit(&backend.profile,WILL_WCP_P1,backend.headroom)){
            backend.headroom_waiting=false;++backend.diag.headroom_credit_released;
        }
        finish_window_wait(now);
        if (!backend.pending && backend.drain_started_us) {
            backend.diag.phy_drain_wait_us += now - backend.drain_started_us;
            backend.drain_started_us = 0;
        }
        const bool failed = status != ESP_NOW_SEND_SUCCESS;
        if (info && info->rate == WIFI_PHY_RATE_MCS7_SGI)
            ++backend.diag.cb_mcs7_sgi;
        if (!info) {
            ++backend.diag.cb_rate_unknown; backend.diag.cb_fail_unknown += failed;
        } else if (info->rate == WIFI_PHY_RATE_6M) {
            ++backend.diag.cb_rate6; backend.diag.cb_fail6 += failed;
        } else if (info->rate == WIFI_PHY_RATE_24M) {
            ++backend.diag.cb_rate24; backend.diag.cb_fail24 += failed;
        } else {
            ++backend.diag.cb_rate_other; backend.diag.cb_fail_other += failed;
        }
        if (status == ESP_NOW_SEND_SUCCESS)
            ++backend.sent_ok;
        else {
            ++backend.sent_failed;
            memset(backend.last_data_us, 0, sizeof(backend.last_data_us));
        }
        ++backend.callbacks;
        portEXIT_CRITICAL(&state_lock);
        /* Driver TX callback has aggregate status, no reliable frame ID.
         * Save already sampled time and release state lock before writing. */
#ifdef WILL_FLOW_TRACE
        WFT_AT(WFT_TX_CB,0,0,0,flow_pending,0,status,(uint32_t)now);
#endif
        notify_owner(false);
        portENTER_CRITICAL(&state_lock);
        --backend.callbacks;
    }
    portEXIT_CRITICAL(&state_lock);
}

static bool hmac(void *ctx, const uint8_t *key, size_t key_length,
                 const uint8_t *data, size_t length, uint8_t digest[32]) {
    (void)ctx;
    return will_hmac_sha256(key, key_length, data, length, digest);
}

static void close_backend(void *ctx) {
    (void)ctx;
    portENTER_CRITICAL(&state_lock);
    backend.active = false;
    portEXIT_CRITICAL(&state_lock);
    if (backend.now) {
        esp_now_unregister_recv_cb();
        esp_now_unregister_send_cb();
        esp_now_deinit();
    }
    if (backend.started)
        esp_wifi_stop();
    if (backend.wifi)
        esp_wifi_deinit();
    for (;;) {
        portENTER_CRITICAL(&state_lock);
        bool idle = backend.callbacks == 0;
        portEXIT_CRITICAL(&state_lock);
        if (idle)
            break;
        vTaskDelay(1);
    }
    if (backend.rx)
        vQueueDelete(backend.rx);
    if (backend.free_slots)
        vQueueDelete(backend.free_slots);
    if (backend.event)
        vSemaphoreDelete(backend.event);
    backend.event = NULL;
    backend.coalesced_wake = false;
    backend.credit_event = false;
    backend.headroom=backend.headroom_waiting=false;backend.headroom_since_us=0;
    backend.drain_started_us = backend.window_started_us = 0;
    backend.window_wait_limit = 0;
    free(backend.pool);
    backend.rx = backend.free_slots = NULL;
    backend.pool = NULL;
    backend.now = backend.started = backend.wifi = backend.fault = false;
    backend.inflight_us = 0;
    backend.pending = 0;
    backend.phy_policy = WILL_ESPNOW_PHY_PROFILE;
    memset(backend.last_data_us, 0, sizeof(backend.last_data_us));
    memset(backend.applied, 0, sizeof(backend.applied));
    memset(backend.peer_mac, 0, sizeof(backend.peer_mac));
}

static will_wcp_status_t map(esp_err_t e) {
    if (e == ESP_OK)
        return WILL_WCP_OK;
    if (e == ESP_ERR_ESPNOW_NO_MEM || e == ESP_ERR_ESPNOW_FULL)
        return WILL_WCP_BUSY;
    if (e == ESP_ERR_ESPNOW_NOT_FOUND)
        return WILL_WCP_NOT_FOUND;
    if (e == ESP_ERR_ESPNOW_ARG)
        return WILL_WCP_INVALID;
    return WILL_WCP_IO;
}

static esp_err_t set_rate(const uint8_t mac[6], will_net_phy_t phy) {
    static const esp_now_rate_config_t rates[] = {
        [WILL_NET_11B_1M] = {.phymode = WIFI_PHY_MODE_11B, .rate = WIFI_PHY_RATE_1M_L},
        [WILL_NET_11G_6M] = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_6M},
        [WILL_NET_11G_24M] = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_24M},
        [WILL_NET_11G_54M] = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_54M},
        [WILL_NET_HT40_150M] = {.phymode = WIFI_PHY_MODE_HT40, .rate = WIFI_PHY_RATE_MCS7_SGI},
        [WILL_NET_HT20_72M2] = {.phymode = WIFI_PHY_MODE_HT20, .rate = WIFI_PHY_RATE_MCS7_SGI},
    };
    esp_now_rate_config_t rate = backend.config.custom_rate
                                     ? backend.config.rate : rates[phy];
    return esp_now_set_peer_rate_config(mac, &rate);
}

static bool has_pending(void) {
    portENTER_CRITICAL(&state_lock);
    bool pending = backend.pending != 0;
    portEXIT_CRITICAL(&state_lock);
    return pending;
}

static void forget_rate(const uint8_t mac[6]) {
    for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (!memcmp(mac, backend.peer_mac[id], sizeof(backend.peer_mac[id]))) {
            backend.applied[id] = WILL_NET_DEFAULT;
            portENTER_CRITICAL(&state_lock);
            backend.last_data_us[id] = 0;
            portEXIT_CRITICAL(&state_lock);
        }
}

will_wcp_status_t will_wcp_espnow_peer_set(const will_wcp_peer_t *peer) {
    if (!peer || !backend.now || peer->encrypted != backend.config.secure ||
        (peer->mac[0] & 1) || !memcmp(peer->mac, backend.local, 6))
        return WILL_WCP_INVALID;
    if (has_pending())
        return WILL_WCP_BUSY;
    esp_now_peer_info_t info = {.channel = backend.config.channel,
                                .ifidx = WIFI_IF_STA,
                                .encrypt = peer->encrypted};
    memcpy(info.peer_addr, peer->mac, sizeof(info.peer_addr));
    memcpy(info.lmk, peer->lmk, sizeof(info.lmk));
    bool existing = esp_now_is_peer_exist(info.peer_addr);
    esp_err_t err =
        existing ? esp_now_mod_peer(&info) : esp_now_add_peer(&info);
    if (err == ESP_OK) {
        forget_rate(info.peer_addr);
        const will_net_phy_t initial = will_net_initial_phy(&backend.profile, backend.phy_policy);
        err = set_rate(info.peer_addr, initial);
        if (err != ESP_OK && !existing) {
            printf("ESP-NOW rate setup failed phy=%u error=%d\n", (unsigned)initial, err);
            esp_now_del_peer(info.peer_addr);
        }
        if (peer->id && peer->id <= WILL_WCP_MAX_NODES) {
            backend.applied[peer->id] = err == ESP_OK ? initial : WILL_NET_DEFAULT;
            memcpy(backend.peer_mac[peer->id], peer->mac, sizeof(peer->mac));
        }
    }
    return map(err);
}

will_wcp_status_t will_wcp_espnow_peer_remove(const uint8_t mac[6]) {
    if (!mac || !backend.now)
        return WILL_WCP_INVALID;
    if (has_pending())
        return WILL_WCP_BUSY;
    esp_err_t err = esp_now_del_peer(mac);
    if (err == ESP_OK)
        forget_rate(mac);
    return map(err);
}

bool will_wcp_espnow_peer_get(const uint8_t mac[6], bool *encrypted) {
    esp_now_peer_info_t info;
    if (!mac || !backend.now || esp_now_get_peer(mac, &info) != ESP_OK)
        return false;
    if (encrypted)
        *encrypted = info.encrypt;
    return true;
}

static will_wcp_status_t open_backend(void *ctx, size_t *limit) {
    const will_wcp_espnow_config_t *config = ctx;
    const uint8_t zero[16] = {0};
    if (!config || backend.rx || !config->channel || config->channel > 13 ||
        (unsigned)config->phy_policy > WILL_ESPNOW_PHY_BUSY_LEASE ||
        (config->custom_rate && config->phy_policy != WILL_ESPNOW_PHY_PROFILE) ||
        config->peer_count > WILL_WCP_MAX_NODES - 1 ||
        (config->secure &&
         (config->peer_count > CONFIG_ESP_WIFI_ESPNOW_MAX_ENCRYPT_NUM ||
          !memcmp(config->pmk, zero, sizeof(zero)))))
        return WILL_WCP_INVALID;
    if (!will_net_profile_resolve(&config->profile, &backend.profile))
        return WILL_WCP_INVALID;
    backend.config.rate = config->rate;
    backend.config.channel = config->channel;
    backend.config.custom_rate = config->custom_rate;
    backend.config.secure = config->secure;
    backend.phy_policy = config->phy_policy;
    memset(backend.last_data_us, 0, sizeof(backend.last_data_us));
    uint8_t depth = backend.profile.rx_depth;
    backend.rx = xQueueCreate(depth + 1, sizeof(uint8_t));
    backend.free_slots = xQueueCreate(depth, sizeof(uint8_t));
    backend.pool = calloc(depth, sizeof(*backend.pool));
    backend.coalesced_wake = config->coalesced_wake;
    if (backend.coalesced_wake) backend.event = xSemaphoreCreateBinary();
    if (!backend.rx || !backend.free_slots || !backend.pool ||
        (backend.coalesced_wake && !backend.event)) {
        close_backend(ctx);
        return WILL_WCP_BUSY;
    }
    for (uint8_t i = 0; i < depth; ++i)
        xQueueSend(backend.free_slots, &i, 0);
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        goto failed;
    wifi_init_config_t wifi = WIFI_INIT_CONFIG_DEFAULT();
    wifi.nvs_enable = 0;
    /* PHY initialization/calibration may use NVS, even if Wi-Fi's
     * ordinary config is in RAM. This lifecycle precedes loader use. */
    if (!will_port_flash_gate_enter()) goto failed;
    err = esp_wifi_init(&wifi);
    will_port_flash_gate_leave();
    if (err != ESP_OK) goto failed;
    backend.wifi = true;
    if (!will_port_flash_gate_enter()) goto failed;
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    will_port_flash_gate_leave();
    if (err != ESP_OK) goto failed;
    backend.started = true;
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK ||
        esp_wifi_set_channel(config->channel, WIFI_SECOND_CHAN_NONE) !=
            ESP_OK ||
        esp_wifi_get_mac(WIFI_IF_STA, backend.local) != ESP_OK ||
        esp_now_init() != ESP_OK)
        goto failed;
    backend.now = true;
    if (!config->custom_rate && backend.profile.control.phy == WILL_NET_HT40_150M) {
        // Match the paired HT40 probe. Both peers must use the same secondary.
        const uint8_t protocols = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
        wifi_bandwidth_t bw;
        if (config->channel != 6 ||
            esp_wifi_set_protocol(WIFI_IF_STA, protocols) != ESP_OK ||
            esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW40) != ESP_OK ||
            esp_wifi_set_channel(config->channel, WIFI_SECOND_CHAN_ABOVE) != ESP_OK ||
            esp_wifi_get_bandwidth(WIFI_IF_STA, &bw) != ESP_OK || bw != WIFI_BW40) {
            printf("ESP-NOW HT40 setup failed channel=%u\n", config->channel);
            goto failed;
        }
    } else if (!config->custom_rate &&
               (backend.profile.control.phy == WILL_NET_HT20_72M2 ||
                backend.profile.data.phy == WILL_NET_HT20_72M2)) {
        // A single 20 MHz channel supports the fixed HT20 default on any
        // configured primary channel and explicit HT20/legacy split profiles.
        // Use the same setup sequence verified on C61: protocol -> width ->
        // primary channel, before adding or configuring any ESP-NOW peer.
        const uint8_t protocols = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
        wifi_bandwidth_t bw;
        if (esp_wifi_set_protocol(WIFI_IF_STA, protocols) != ESP_OK ||
            esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20) != ESP_OK ||
            esp_wifi_set_channel(config->channel, WIFI_SECOND_CHAN_NONE) != ESP_OK ||
            esp_wifi_get_bandwidth(WIFI_IF_STA, &bw) != ESP_OK || bw != WIFI_BW20) {
            printf("ESP-NOW HT20 setup failed channel=%u\n", config->channel);
            goto failed;
        }
    }
    uint32_t version;
    if (esp_now_get_version(&version) != ESP_OK ||
        (version != 1 && version != 2))
        goto failed;
    *limit = version == 2 ? ESP_NOW_MAX_DATA_LEN_V2 : ESP_NOW_MAX_DATA_LEN;
    if (config->secure && esp_now_set_pmk(config->pmk) != ESP_OK)
        goto failed;
    for (size_t i = 0; i < config->peer_count; ++i)
        if (will_wcp_espnow_peer_set(&config->peers[i]) != WILL_WCP_OK)
            goto failed;
    esp_now_peer_num_t peers;
    if (esp_now_get_peer_num(&peers) != ESP_OK ||
        (size_t)peers.total_num != config->peer_count ||
        (config->secure && (size_t)peers.encrypt_num != config->peer_count))
        goto failed;
    if (esp_now_register_recv_cb(receive_cb) != ESP_OK ||
        esp_now_register_send_cb(send_cb) != ESP_OK)
        goto failed;
    portENTER_CRITICAL(&state_lock);
    backend.sent_ok = backend.sent_failed = backend.dropped = 0;
    memset(&backend.diag, 0, sizeof(backend.diag));
    backend.drain_started_us = backend.window_started_us = 0;
    backend.window_wait_limit = 0;
    backend.active = true;
    portEXIT_CRITICAL(&state_lock);
    return WILL_WCP_OK;
failed:
    close_backend(ctx);
    return WILL_WCP_IO;
}

/* All state transitions which can fault the backend run on its owner. */
static void check_watchdog(int64_t now_us) {
    if (backend.inflight_us && !backend.fault &&
        now_us - backend.inflight_us >= (int64_t)backend.profile.timeout_ms * 1000) {
        ++backend.sent_failed;
        backend.fault = true;
    }
}

typedef enum { PHY_DATA, PHY_FEEDBACK, PHY_MAINTENANCE, PHY_BUSINESS } phy_class_t;
static phy_class_t phy_class(const will_wcp_header_t *h) {
    if (h->flags & 3) return PHY_DATA;
    switch (h->type) {
    case WILL_WCP_ACK: case WILL_WCP_NACK: case WILL_WCP_WINDOW: case WILL_WCP_CANCEL:
        return PHY_FEEDBACK;
    case WILL_WCP_JOIN: case WILL_WCP_JOIN_REPLY: case WILL_WCP_HEARTBEAT:
    case WILL_WCP_LEAVE: case WILL_WCP_TIME:
        return PHY_MAINTENANCE;
    default: return PHY_BUSINESS;
    }
}

/* Called under state_lock. Never count preflight refusals as SDK BUSY. */
static void window_refusal(unsigned lane, phy_class_t cls, unsigned limit, int64_t now, bool preflight) {
    will_wcp_espnow_diag_t *d = &backend.diag;
    if (preflight) {
        ++d->window_preflight_blocked[lane];
        if (cls == PHY_FEEDBACK) ++d->window_preflight_feedback;
        if (cls == PHY_BUSINESS) ++d->window_preflight_business;
        if (cls == PHY_MAINTENANCE) ++d->window_preflight_maintenance;
    } else {
        ++d->window_busy;
        ++d->window_busy_lane[lane];
        if (cls == PHY_FEEDBACK) ++d->window_busy_feedback;
        if (cls == PHY_BUSINESS) ++d->window_busy_business;
        if (cls == PHY_MAINTENANCE) ++d->window_busy_maintenance;
    }
    if (!backend.window_started_us) {
        backend.window_started_us = now ? now : 1;
        backend.window_wait_limit = limit;
    } else if (limit < backend.window_wait_limit) backend.window_wait_limit = limit;
}

static bool positive_feedback(const will_wcp_header_t *h, const uint8_t *data,
                              size_t header_size, size_t len) {
    if (h->type == WILL_WCP_ACK) return true;
    /* Zero bitmap (BUSY) and negative/cancellation feedback stay at the
     * original control rate. Only already authenticated outgoing feedback. */
    return h->type == WILL_WCP_WINDOW && h->length == 9 &&
           header_size <= len && len - header_size >= 9 &&
           will_wcp_read_le(data + header_size + 1, 8) != 0;
}

static will_wcp_status_t send_frame(void *ctx, const uint8_t mac[6],
                                    const uint8_t *data, size_t len) {
    (void)ctx;
    will_wcp_header_t header;
    size_t header_size;
    if (!will_wcp_inspect(data, len, &header, &header_size) ||
        header.dst > WILL_WCP_MAX_NODES)
        return WILL_WCP_INVALID;
    if (!header.dst) {
        static const uint8_t group[6]={255,255,255,255,255,255};
        if (!backend.config.secure || memcmp(mac,group,6) || data[0]!='W' || data[1]!='B')
            return WILL_WCP_INVALID;
        /* Provision only on first broadcast, after checking unicast peer counts. */
        if (memcmp(backend.peer_mac[0],group,6)) {
            if (has_pending()) return WILL_WCP_BUSY;
            esp_now_peer_info_t info={.channel=backend.config.channel,.ifidx=WIFI_IF_STA};
            memcpy(info.peer_addr,group,6);
            if (!esp_now_is_peer_exist(group)) {
                esp_err_t added=esp_now_add_peer(&info);
                if (added!=ESP_OK) return map(added);
            }
            const will_net_phy_t initial = will_net_initial_phy(&backend.profile, backend.phy_policy);
            esp_err_t configured=set_rate(group,initial);
            if (configured!=ESP_OK) return map(configured);
            backend.applied[0]=initial;
            memcpy(backend.peer_mac[0],group,6);
        }
    }
    const phy_class_t cls = phy_class(&header);
    const bool same_peer = !memcmp(mac, backend.peer_mac[header.dst], 6);
    const bool feedback = cls == PHY_FEEDBACK && positive_feedback(&header,data,header_size,len);
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (header.type == WILL_WCP_JOIN || header.type == WILL_WCP_JOIN_REPLY)
        backend.last_data_us[header.dst] = 0;
    const int64_t last = backend.last_data_us[header.dst];
    const bool fresh = backend.config.secure && (header.flags & WILL_WCP_AUTH) &&
                       same_peer && feedback && last &&
                       now >= last && now-last <= FEEDBACK_LEASE_US;
    will_net_phy_choice_t choice = will_net_phy_select(&backend.profile, header.flags & 3,
        backend.phy_policy, backend.applied[header.dst], fresh);
    will_net_plane_t plane = choice.plane;
    unsigned original_limit=plane.window;
    if((header.flags&3)<=WILL_WCP_P2 && backend.headroom)
        plane.window=will_net_credit_limit(&backend.profile,header.flags&3,true);
    bool changed_rate = !backend.config.custom_rate &&
        (backend.applied[header.dst] != plane.phy || !same_peer);
    check_watchdog(now);
    if (!backend.active || backend.fault || backend.pending >= plane.window ||
        (changed_rate && backend.pending)) {
        bool fault = backend.fault || !backend.active;
        if (!fault) {
            if (changed_rate && backend.pending) {
                ++backend.diag.phy_drain_busy;
                if (!backend.drain_started_us) backend.drain_started_us = now;
            }
            if (backend.pending >= plane.window){
                if(plane.window<original_limit && backend.pending<original_limit){
                    ++backend.diag.headroom_refused;backend.headroom_waiting=true;
                }else window_refusal(header.flags & 3, cls, original_limit, now, false);
            }
        }
        portEXIT_CRITICAL(&state_lock);
        return fault ? WILL_WCP_IO : WILL_WCP_BUSY;
    }
    portEXIT_CRITICAL(&state_lock);
    /* The owner is the only submitter. With no pending sends a rate change
     * cannot alter the PHY of any frame already given to ESP-NOW. */
    if (changed_rate) {
        esp_err_t err = set_rate(mac, plane.phy);
        if (err != ESP_OK) {
            if (map(err) == WILL_WCP_BUSY) {
                portENTER_CRITICAL(&state_lock);
                ++backend.diag.sdk_busy;
                portEXIT_CRITICAL(&state_lock);
            }
            return map(err);
        }
        portENTER_CRITICAL(&state_lock);
        ++backend.diag.phy_changes;
        if (cls == PHY_DATA) ++backend.diag.rate_changes_data;
        else if (cls == PHY_FEEDBACK) ++backend.diag.rate_changes_feedback;
        else if (cls == PHY_MAINTENANCE) ++backend.diag.rate_changes_maintenance;
        else ++backend.diag.rate_changes_business;
        portEXIT_CRITICAL(&state_lock);
        backend.applied[header.dst] = plane.phy;
        memcpy(backend.peer_mac[header.dst], mac, 6);
    }
    now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    /* A MAC failure can invalidate a lease between selection and reservation.
     * Recompute on the next owner attempt instead of reusing a stale choice.
     * As with every submit, a callback after reservation affects future frames. */
    if (choice.reused && (!backend.last_data_us[header.dst] ||
        now < backend.last_data_us[header.dst] ||
        now - backend.last_data_us[header.dst] > FEEDBACK_LEASE_US)) {
        portEXIT_CRITICAL(&state_lock);
        return WILL_WCP_BUSY;
    }
    if (!backend.pending++)
        backend.inflight_us = now ? now : 1;
    /* Record the tentative lease before submit: a failure callback may
     * run before esp_now_send returns and must be able to revoke it. */
    if (backend.phy_policy == WILL_ESPNOW_PHY_BUSY_LEASE && !backend.config.custom_rate &&
        cls == PHY_DATA && plane.phy == backend.profile.data.phy)
        backend.last_data_us[header.dst] = now ? now : 1;
    portEXIT_CRITICAL(&state_lock);
    /* Timestamp captured when driver credit reserved, not an SDK queue
     * acceptance: esp_now_send is called synchronously immediately after. */
    WFT_AT(WFT_TX_DRIVER_ENQUEUE,header.type,header.dst,(header.fragment&63)|((header.flags&3)<<6),
           header.transaction,header.sequence,len,(uint32_t)now);
    WST(WST_SUBMIT,header.type,header.transaction,header.sequence);
    WFT_EVENT(WFT_TX_SUBMIT,header.type,header.dst,(header.fragment&63)|((header.flags&3)<<6),header.transaction,header.sequence,len);
    esp_err_t err = esp_now_send(mac, data, len);
    if (err != ESP_OK) {
        WST(WST_REJECT,header.type,header.transaction,header.sequence);
        WFT_EVENT(WFT_TX_REJECT,header.type,header.dst,(header.fragment&63)|((header.flags&3)<<6),header.transaction,header.sequence,(uint32_t)err);
        portENTER_CRITICAL(&state_lock);
        if (!--backend.pending) {
            backend.inflight_us = 0;
            if (backend.drain_started_us) {
                backend.diag.phy_drain_wait_us += esp_timer_get_time() - backend.drain_started_us;
                backend.drain_started_us = 0;
            }
        }
        finish_window_wait(esp_timer_get_time());
        if (cls == PHY_DATA || choice.reused) backend.last_data_us[header.dst] = 0;
        if (map(err) == WILL_WCP_BUSY) ++backend.diag.sdk_busy;
        portEXIT_CRITICAL(&state_lock);
    } else {
        portENTER_CRITICAL(&state_lock);
        will_wcp_espnow_diag_t *d = &backend.diag;
        if (backend.config.custom_rate) ++d->custom_phy_tx;
        else if (plane.phy == backend.profile.control.phy) {
            if (cls == PHY_DATA) ++d->data_on_control; else ++d->control_on_control;
        } else if (plane.phy == backend.profile.data.phy) {
            if (cls == PHY_DATA) ++d->data_on_data;
            else {
                ++d->control_on_data;
                if (cls == PHY_FEEDBACK) ++d->feedback_on_data;
                else if (cls == PHY_MAINTENANCE) ++d->maintenance_on_data;
                else ++d->business_p0_on_data;
            }
        }
        if (choice.reused) ++d->lease_reused;
        portEXIT_CRITICAL(&state_lock);
    }
    return map(err);
}

static bool can_send_lane(void *ctx, uint8_t lane, uint8_t type) {
    (void)ctx;
    if (lane > WILL_WCP_P2) return true;
    portENTER_CRITICAL(&state_lock);
    int64_t now = esp_timer_get_time();
    check_watchdog(now);
    bool fixed = backend.phy_policy == WILL_ESPNOW_PHY_FIXED_DATA ||
                 backend.phy_policy == WILL_ESPNOW_PHY_FIXED_CONTROL ||
                 (backend.phy_policy == WILL_ESPNOW_PHY_PROFILE &&
                  backend.profile.control.phy == backend.profile.data.phy);
    unsigned original=will_net_credit_limit(&backend.profile,lane,false);
    unsigned limit=will_net_credit_limit(&backend.profile,lane,backend.headroom);
    bool blocked = fixed && backend.active && !backend.fault && backend.pending >= limit;
    if (blocked) {
        will_wcp_header_t h = {.flags = lane, .type = type};
        if(limit<original && backend.pending<original){
            ++backend.diag.headroom_refused;backend.headroom_waiting=true;
        }else window_refusal(lane, phy_class(&h), original, now, true);
    }
    portEXIT_CRITICAL(&state_lock);
    return !blocked;
}

/* Side-effect-free readiness query: a local callback/watchdog must
 * remain armed. Split-rate PHY transitions and SDK no-memory without
 * pending work keep the normal bounded poll instead. */
static bool credit_waiting(void *ctx,uint8_t lane,uint8_t type) {
    (void)ctx; (void)type;
    portENTER_CRITICAL(&state_lock);
    bool fixed = will_net_credit_compatible(&backend.profile, backend.phy_policy,
                                            backend.config.custom_rate);
    unsigned limit=will_net_credit_limit(&backend.profile,lane,backend.headroom);
    bool wait=fixed && (lane==UINT8_MAX||lane<=WILL_WCP_P2) && limit &&
        backend.active&&!backend.fault&&backend.inflight_us&&backend.pending>=limit;
    portEXIT_CRITICAL(&state_lock);
    return wait;
}

/* Transition only on owner-observed ready state changes; never wait, print,
 * or send here. Credit completion callbacks already wake the owner. */
static bool headroom_compatible(void){
    return backend.active && !backend.fault && backend.profile.control.window>1 &&
        backend.profile.data.window>=backend.profile.control.window &&
        will_net_credit_compatible(&backend.profile,backend.phy_policy,backend.config.custom_rate);
}
static bool set_data_headroom(void *ctx,bool ready){
    (void)ctx;portENTER_CRITICAL(&state_lock);
    bool ok=headroom_compatible();
    bool on=ready && ok;
    if(on!=backend.headroom){
        const int64_t now=esp_timer_get_time();
        if(on){++backend.diag.headroom_enter;backend.headroom_since_us=now;}
        else{
            ++backend.diag.headroom_leave;
            if(now>=backend.headroom_since_us)backend.diag.headroom_active_us+=now-backend.headroom_since_us;
            backend.headroom_since_us=0;backend.headroom_waiting=false;
        }
        backend.headroom=on;
    }
    portEXIT_CRITICAL(&state_lock);
    return ok;
}
static bool control_credit_ready(void *ctx){
    (void)ctx;portENTER_CRITICAL(&state_lock);
    bool ready=backend.active&&!backend.fault&&backend.pending<backend.profile.control.window&&
        will_net_credit_compatible(&backend.profile,backend.phy_policy,backend.config.custom_rate);
    portEXIT_CRITICAL(&state_lock);
    return ready;
}

static uint64_t deadline_now_ms(void *ctx) { (void)ctx; return (uint64_t)esp_timer_get_time() / 1000; }
static uint64_t trace_now_us(void *ctx) { (void)ctx;return (uint64_t)esp_timer_get_time(); }

static bool can_send(void *ctx) {
    (void)ctx;
    portENTER_CRITICAL(&state_lock);
    unsigned limit=will_net_credit_limit(&backend.profile,UINT8_MAX,backend.headroom);
    check_watchdog(esp_timer_get_time());
    bool available = backend.active && !backend.fault && backend.pending < limit;
    if (backend.active && !backend.fault && !available) ++backend.diag.can_send_blocked;
    portEXIT_CRITICAL(&state_lock);
    return available;
}

will_wcp_transport_t
will_wcp_espnow_transport(const will_wcp_espnow_config_t *config) {
    return (will_wcp_transport_t){.open = open_backend,
                                  .close = close_backend,
                                  .send = send_frame,
                                  .can_send = can_send,
                                  .can_send_lane = can_send_lane,
                                  .credit_waiting = credit_waiting,
                                  .now_us = trace_now_us,
                                  .deadline_now_ms = deadline_now_ms,
                                  .set_data_headroom=set_data_headroom,
                                  .control_credit_ready=control_credit_ready,
                                  .hmac = hmac,
                                  .ctx = (void *)config};
}

/* Called by a registered worker before it waits for its owner. The event
 * coalesces control-only work independently of the pool of data RX slots. */
void will_wcp_espnow_wake(void) {
    portENTER_CRITICAL(&state_lock);
    bool active = backend.active;
    if (active) ++backend.callbacks;
    portEXIT_CRITICAL(&state_lock);
    if (!active) return;
    notify_owner(false);
    portENTER_CRITICAL(&state_lock);
    --backend.callbacks;
    portEXIT_CRITICAL(&state_lock);
}

bool will_wcp_espnow_set_coalesced_wake(bool enabled) {
    /* Owner only. Lazily allocate once; never free while callbacks can
     * reference it. Default-off production uses no additional semaphore. */
    if (!backend.active) return false;
    if (enabled && !backend.event) {
        SemaphoreHandle_t event = xSemaphoreCreateBinary();
        if (!event) return false;
        portENTER_CRITICAL(&state_lock);
        backend.event = event;
        portEXIT_CRITICAL(&state_lock);
    }
    portENTER_CRITICAL(&state_lock);
    backend.coalesced_wake = enabled;
    portEXIT_CRITICAL(&state_lock);
    /* Wake the new path against callbacks racing the selection change.
     * On the coalesced path the owner also checks/drains the RX FIFO before
     * waiting, so stale marker/data cannot strand work across transition. */
    notify_owner(false);
    return true;
}

bool will_wcp_espnow_set_phy_policy(will_wcp_espnow_phy_policy_t policy) {
    if ((unsigned)policy > WILL_ESPNOW_PHY_BUSY_LEASE) return false;
    portENTER_CRITICAL(&state_lock);
    bool ok = backend.active && !backend.fault &&
              (!backend.config.custom_rate || policy == WILL_ESPNOW_PHY_PROFILE) &&
              (!backend.headroom || will_net_credit_compatible(&backend.profile,policy,backend.config.custom_rate));
    if (ok && backend.phy_policy != policy) {
        backend.phy_policy = policy;
        memset(backend.last_data_us,0,sizeof(backend.last_data_us));
        ++backend.diag.policy_changes;
    }
    portEXIT_CRITICAL(&state_lock);
    return ok;
}

bool will_wcp_espnow_phy_idle(void) {
    portENTER_CRITICAL(&state_lock);
    const bool idle = backend.active && !backend.fault && !backend.pending;
    portEXIT_CRITICAL(&state_lock);
    return idle;
}

bool will_wcp_espnow_diag_sample(will_wcp_espnow_diag_t *out) {
    if (!out) return false;
    portENTER_CRITICAL(&state_lock);
    *out = backend.diag;
    out->pending = backend.pending;
    if(backend.headroom){
        int64_t now=esp_timer_get_time();
        if(now>=backend.headroom_since_us)out->headroom_active_us+=now-backend.headroom_since_us;
    }
    bool active = backend.active;
    portEXIT_CRITICAL(&state_lock);
    return active;
}

bool will_wcp_espnow_step(will_wcp_t *wcp, will_wcp_espnow_tick_t tick,
                          void *ctx) {
    /* Legacy hooks need an idle tick, not an always-ready busy loop.
     * A network deadline or received frame can still wake the owner sooner. */
    uint64_t deadline = tick ? (uint64_t)esp_timer_get_time() / 1000 +
                                 will_kernel_tick_period_ms(configTICK_RATE_HZ)
                             : UINT64_MAX;
    return will_wcp_espnow_until(wcp, tick, ctx, deadline);
}
bool will_wcp_espnow_until(will_wcp_t *wcp, will_wcp_espnow_tick_t tick,
                           void *ctx, uint64_t service_deadline) {
    if (!wcp || !backend.rx || backend.fault)
        return false;
    if (wcp->credit_wait && !backend.event) {
        SemaphoreHandle_t event = xSemaphoreCreateBinary();
        if (!event) return false;
        portENTER_CRITICAL(&state_lock);
        backend.event = event;
        portEXIT_CRITICAL(&state_lock);
    }
    portENTER_CRITICAL(&state_lock);
    bool switched = backend.credit_event != wcp->credit_wait;
    backend.credit_event = wcp->credit_wait;
    portEXIT_CRITICAL(&state_lock);
    uint64_t deadline = will_wcp_next_deadline(wcp);
    if (service_deadline < deadline)
        deadline = service_deadline;
    portENTER_CRITICAL(&state_lock);
    int64_t inflight_us = backend.inflight_us;
    portEXIT_CRITICAL(&state_lock);
    if (inflight_us) {
        uint64_t watchdog = (inflight_us + 999) / 1000 + backend.profile.timeout_ms;
        if (watchdog < deadline)
            deadline = watchdog;
    }
    uint64_t start = esp_timer_get_time() / 1000;
    TickType_t wait = portMAX_DELAY;
    if (deadline != UINT64_MAX) {
        uint32_t ticks = will_kernel_wait_ticks(start, deadline, configTICK_RATE_HZ);
        wait = ticks >= portMAX_DELAY ? portMAX_DELAY - 1 : ticks;
    }
    uint8_t index;
    bool received;
    if (switched) wait = 0;
    if (backend.coalesced_wake || backend.credit_event) {
        /* The producer posts the RX index or updates credit before give.
         * Checking the FIFO then taking a binary semaphore is race-free:
         * arrivals between check and sleep leave a pending token. A FIFO
         * that remains nonempty after the batch limit triggers next step. */
        received = xQueueReceive(backend.rx, &index, 0) == pdTRUE;
        if (!received) {
            xSemaphoreTake(backend.event, wait);
            received = xQueueReceive(backend.rx, &index, 0) == pdTRUE;
        } else xSemaphoreTake(backend.event, 0);
    } else received = xQueueReceive(backend.rx, &index, wait) == pdTRUE;
    bool useful_rx = false;
    uint64_t now = esp_timer_get_time() / 1000;
    net_refresh_tx(wcp);
    /* With credit waiting enabled, completion-only RX_WAKE tokens no
     * longer count against the eight real-frame batch. A second absolute
     * dequeue cap bounds owner work even under concurrent callbacks. */
    const bool credit_mode=wcp->credit_wait;
    unsigned rx_budget = 8;
    const unsigned dequeue_cap = credit_mode ? (unsigned)backend.profile.rx_depth + 12u : 8u;
    unsigned actual_rx=0,skipped=0;
    for (unsigned i=0; received && i<dequeue_cap; ++i) {
        if (index < backend.profile.rx_depth) {
            useful_rx = true;
            const rx_item_t *rx = &backend.pool[index];
            ++actual_rx;
            const uint64_t dispatch_us=(uint64_t)esp_timer_get_time();
            uint32_t queued=(uint32_t)dispatch_us-rx->queued_us;
            portENTER_CRITICAL(&state_lock);
            ++backend.diag.rx_queue_samples;
            backend.diag.rx_queue_us_total += queued;
            if (queued > backend.diag.rx_queue_us_max) backend.diag.rx_queue_us_max = queued;
            portEXIT_CRITICAL(&state_lock);
#if defined(WILL_SHORT_TRACE) || defined(WILL_FLOW_TRACE)
            will_wcp_header_t wh; size_t hdr;
            /* Optional structurally decoded observations prior to auth;
             * a downstream matched ACK/PAGE_PUBLISH is authenticated. */
            if(
#ifndef WILL_SHORT_TRACE
                will_ft_enabled() &&
#endif
                will_wcp_inspect(rx->data,rx->length,&wh,&hdr)){
              WSTAT(WST_RX,wh.type,wh.transaction,wh.sequence,rx->entered_us);
              WSTAT(WST_DISPATCH,wh.type,wh.transaction,wh.sequence,(uint32_t)dispatch_us);
              if(rx->entered_us){
                WFT_AT(WFT_RX_CALLBACK,wh.type,wh.src,(wh.fragment&63)|((wh.flags&3)<<6),wh.transaction,wh.sequence,rx->length,rx->entered_us);
              }
              WFT_AT(WFT_RX_DISPATCH,wh.type,wh.src,(wh.fragment&63)|((wh.flags&3)<<6),wh.transaction,wh.sequence,rx->length,(uint32_t)dispatch_us);
            }
#endif
            will_wcp_receive_observed(wcp,rx->source,rx->data,rx->length,
                                      dispatch_us-queued,dispatch_us);
            xQueueSend(backend.free_slots, &index, 0);
            /* Handler has returned, terminal receipt/ACK is queued, and
             * the borrowed RX slot has been returned. Give feedback a
             * single opportunity, never launch an unrelated data burst. */
            if(wcp->rx_ready_pending && wcp->rx_ready_pending(wcp->rx_ready_ctx)){
                if(!backend.fault && wcp->control_count && !net_credit_defer(wcp,0))
                    (void)net_send_control(wcp);
                wcp->rx_ready_notify(wcp->rx_ready_ctx);
            }
        } else if (index==RX_WAKE) ++skipped;
        if (credit_mode && actual_rx == 8 && rx_budget == 8 &&
            uxQueueMessagesWaiting(backend.rx)) {
            net_refresh_tx(wcp);
            for (unsigned slot = 0; slot < TX_SLOTS && rx_budget == 8; ++slot) {
                const tx_t *tx = &wcp->tx[slot];
                if (!tx->dst || tx->reserved || tx->busy_until > wcp->now) continue;
                uint64_t pending = tx->sent & ~tx->acknowledged & ~tx->fast;
                for (unsigned f = 0; f < tx->count; ++f)
                    if ((pending & bit(f)) && tx->deadline[f] <= wcp->now) {
                        rx_budget = 12;
                        wcp->draining_feedback = true;
                        break;
                    }
            }
        }
        if (i+1>=dequeue_cap || actual_rx>=rx_budget) break;
        received=xQueueReceive(backend.rx,&index,0)==pdTRUE;
    }
    wcp->draining_feedback = false;
    now = (uint64_t)esp_timer_get_time() / 1000;
    will_wcp_advance(wcp, now);
    portENTER_CRITICAL(&state_lock);
    check_watchdog(esp_timer_get_time());
    ++backend.diag.owner_steps;
    backend.diag.credit_wake_markers_skipped+=skipped;
    if (!useful_rx) ++backend.diag.owner_idle_steps;
    uint32_t ok = backend.sent_ok, failed = backend.sent_failed,
             dropped = backend.dropped;
    backend.sent_ok = backend.sent_failed = backend.dropped = 0;
    portEXIT_CRITICAL(&state_lock);
    will_wcp_link_stats(wcp, ok, failed, dropped);
    if (!backend.fault) {
#ifdef WILL_SHORT_TRACE
        int early=will_st_take_short();
        if(early){net_refresh_tx(wcp); WST(WST_EARLY,0,0,1); net_flush_budget(wcp,1);}
#endif
        if (tick)
            tick(wcp, now, ctx);
        net_refresh_tx(wcp);
#ifdef WILL_SHORT_TRACE
        net_flush_budget(wcp,early?7:8); /* normal ordering, same total budget */
#else
        will_wcp_flush(wcp);
#endif
    }
    return !backend.fault;
}

esp_err_t will_wcp_espnow_next_epoch(uint8_t id, uint64_t *epoch) {
    if (!epoch || !id || id > WILL_WCP_MAX_NODES)
        return ESP_ERR_INVALID_ARG;
    if (!will_port_flash_gate_enter()) return ESP_ERR_TIMEOUT;
    esp_err_t err = nvs_flash_init();
    nvs_handle_t handle;
    if (err == ESP_OK)
        err = nvs_open("will_wcp", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        will_port_flash_gate_leave();
        return err;
    }
    char key[12];
    snprintf(key, sizeof(key), "epoch_%u", id);
    uint64_t previous = 0;
    err = nvs_get_u64(handle, key, &previous);
    if (err == ESP_ERR_NVS_NOT_FOUND)
        err = ESP_OK;
    if (err == ESP_OK)
        err = previous == UINT64_MAX ? ESP_ERR_INVALID_STATE
                                     : nvs_set_u64(handle, key, previous + 1);
    if (err == ESP_OK)
        err = nvs_commit(handle);
    nvs_close(handle);
    will_port_flash_gate_leave();
    if (err == ESP_OK)
        *epoch = previous + 1;
    return err;
}
