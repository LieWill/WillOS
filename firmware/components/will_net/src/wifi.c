#include "esp_event.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "willos/idf_crypto.h"
#include "net_internal.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/kernel/deadline.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RX_WAKE = UINT8_MAX };

typedef struct {
    uint8_t source[6];
    uint16_t length;
    uint8_t data[WILL_WCP_MAX_FRAME];
} rx_item_t;
static struct {
    QueueHandle_t rx, free_slots;
    rx_item_t *pool;
    unsigned callbacks;
    will_wcp_espnow_config_t config;
    will_net_profile_t profile;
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

static void receive_cb(const esp_now_recv_info_t *info, const uint8_t *data,
                       int length) {
    if (!info || !info->src_addr || !info->des_addr || !data || length <= 0 ||
        length > WILL_WCP_MAX_FRAME)
        return;
    portENTER_CRITICAL(&state_lock);
    bool active = backend.active;
    if (active)
        ++backend.callbacks;
    portEXIT_CRITICAL(&state_lock);
    if (!active)
        return;
    bool dropped = false;
    uint8_t index;
    if (!memcmp(info->des_addr, backend.local, 6)) {
        if (xQueueReceive(backend.free_slots, &index, 0) != pdTRUE) {
            dropped = true;
        } else {
            rx_item_t *item = &backend.pool[index];
            memcpy(item->source, info->src_addr, 6);
            item->length = length;
            memcpy(item->data, data, length);
            if (xQueueSend(backend.rx, &index, 0) != pdTRUE) {
                xQueueSend(backend.free_slots, &index, 0);
                dropped = true;
            }
        }
    }
    portENTER_CRITICAL(&state_lock);
    backend.dropped += dropped;
    --backend.callbacks;
    portEXIT_CRITICAL(&state_lock);
}

static void send_cb(const esp_now_send_info_t *info,
                    esp_now_send_status_t status) {
    (void)info;
    portENTER_CRITICAL(&state_lock);
    if (backend.active && backend.pending) {
        backend.inflight_us = --backend.pending ? esp_timer_get_time() : 0;
        if (status == ESP_NOW_SEND_SUCCESS)
            ++backend.sent_ok;
        else
            ++backend.sent_failed;
        ++backend.callbacks;
        portEXIT_CRITICAL(&state_lock);
        uint8_t wake = RX_WAKE;
        xQueueSend(backend.rx, &wake, 0);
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
    free(backend.pool);
    backend.rx = backend.free_slots = NULL;
    backend.pool = NULL;
    backend.now = backend.started = backend.wifi = backend.fault = false;
    backend.inflight_us = 0;
    backend.pending = 0;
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
        if (!memcmp(mac, backend.peer_mac[id], sizeof(backend.peer_mac[id])))
            backend.applied[id] = WILL_NET_DEFAULT;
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
        err = set_rate(info.peer_addr, backend.profile.control.phy);
        if (err != ESP_OK && !existing)
            esp_now_del_peer(info.peer_addr);
        if (peer->id && peer->id <= WILL_WCP_MAX_NODES) {
            backend.applied[peer->id] = err == ESP_OK
                                          ? backend.profile.control.phy
                                          : WILL_NET_DEFAULT;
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
        config->peer_count > WILL_WCP_MAX_NODES - 1 ||
        (config->secure &&
         (config->peer_count > CONFIG_ESP_WIFI_ESPNOW_MAX_ENCRYPT_NUM ||
          !memcmp(config->pmk, zero, sizeof(zero)))))
        return WILL_WCP_INVALID;
    if (!will_net_profile_resolve(&config->profile, &backend.profile))
        return WILL_WCP_INVALID;
    backend.config = *config;
    uint8_t depth = backend.profile.rx_depth;
    backend.rx = xQueueCreate(depth + 1, sizeof(uint8_t));
    backend.free_slots = xQueueCreate(depth, sizeof(uint8_t));
    backend.pool = calloc(depth, sizeof(*backend.pool));
    if (!backend.rx || !backend.free_slots || !backend.pool) {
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
    if (esp_wifi_init(&wifi) != ESP_OK)
        goto failed;
    backend.wifi = true;
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_start() != ESP_OK)
        goto failed;
    backend.started = true;
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK ||
        esp_wifi_set_channel(config->channel, WIFI_SECOND_CHAN_NONE) !=
            ESP_OK ||
        esp_wifi_get_mac(WIFI_IF_STA, backend.local) != ESP_OK ||
        esp_now_init() != ESP_OK)
        goto failed;
    backend.now = true;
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

static will_wcp_status_t send_frame(void *ctx, const uint8_t mac[6],
                                    const uint8_t *data, size_t len) {
    (void)ctx;
    will_wcp_header_t header;
    size_t header_size;
    if (!will_wcp_inspect(data, len, &header, &header_size) ||
        !header.dst || header.dst > WILL_WCP_MAX_NODES)
        return WILL_WCP_INVALID;
    will_net_plane_t plane = will_net_plane(&backend.profile, header.flags & 3);
    bool changed_rate = !backend.config.custom_rate &&
        (backend.applied[header.dst] != plane.phy ||
         memcmp(mac, backend.peer_mac[header.dst], 6));
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    check_watchdog(now);
    if (!backend.active || backend.fault || backend.pending >= plane.window ||
        (changed_rate && backend.pending)) {
        bool fault = backend.fault || !backend.active;
        portEXIT_CRITICAL(&state_lock);
        return fault ? WILL_WCP_IO : WILL_WCP_BUSY;
    }
    portEXIT_CRITICAL(&state_lock);
    /* The owner is the only submitter. With no pending sends a rate change
     * cannot alter the PHY of any frame already given to ESP-NOW. */
    if (changed_rate) {
        esp_err_t err = set_rate(mac, plane.phy);
        if (err != ESP_OK)
            return map(err);
        backend.applied[header.dst] = plane.phy;
        memcpy(backend.peer_mac[header.dst], mac, 6);
    }
    now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (!backend.pending++)
        backend.inflight_us = now ? now : 1;
    portEXIT_CRITICAL(&state_lock);
    esp_err_t err = esp_now_send(mac, data, len);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&state_lock);
        if (!--backend.pending)
            backend.inflight_us = 0;
        portEXIT_CRITICAL(&state_lock);
    }
    return map(err);
}

static bool can_send(void *ctx) {
    (void)ctx;
    uint8_t control = backend.profile.control.window, data = backend.profile.data.window;
    unsigned limit = control > data ? control : data;
    portENTER_CRITICAL(&state_lock);
    check_watchdog(esp_timer_get_time());
    bool available = backend.active && !backend.fault && backend.pending < limit;
    portEXIT_CRITICAL(&state_lock);
    return available;
}

will_wcp_transport_t
will_wcp_espnow_transport(const will_wcp_espnow_config_t *config) {
    return (will_wcp_transport_t){.open = open_backend,
                                  .close = close_backend,
                                  .send = send_frame,
                                  .can_send = can_send,
                                  .hmac = hmac,
                                  .ctx = (void *)config};
}

/* Called by a registered worker before it waits for its owner. A full
 * queue already guarantees a wake. Workers join before backend shutdown. */
void will_wcp_espnow_wake(void) {
    uint8_t wake = RX_WAKE;
    if (backend.rx)
        xQueueSend(backend.rx, &wake, 0);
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
    bool received = xQueueReceive(backend.rx, &index, wait) == pdTRUE;
    uint64_t now = esp_timer_get_time() / 1000;
    will_wcp_advance(wcp, now);
    for (unsigned i = 0; received && i < 8; ++i) {
        if (index < backend.profile.rx_depth) {
            const rx_item_t *rx = &backend.pool[index];
            will_wcp_receive(wcp, rx->source, rx->data, rx->length);
            xQueueSend(backend.free_slots, &index, 0);
        }
        if (i + 1 < 8)
            received = xQueueReceive(backend.rx, &index, 0) == pdTRUE;
    }
    portENTER_CRITICAL(&state_lock);
    check_watchdog(esp_timer_get_time());
    uint32_t ok = backend.sent_ok, failed = backend.sent_failed,
             dropped = backend.dropped;
    backend.sent_ok = backend.sent_failed = backend.dropped = 0;
    portEXIT_CRITICAL(&state_lock);
    will_wcp_link_stats(wcp, ok, failed, dropped);
    if (!backend.fault) {
        if (tick)
            tick(wcp, now, ctx);
        will_wcp_flush(wcp);
    }
    return !backend.fault;
}

esp_err_t will_wcp_espnow_next_epoch(uint8_t id, uint64_t *epoch) {
    if (!epoch || !id || id > WILL_WCP_MAX_NODES)
        return ESP_ERR_INVALID_ARG;
    esp_err_t err = nvs_flash_init();
    nvs_handle_t handle;
    if (err != ESP_OK)
        return err;
    err = nvs_open("will_wcp", NVS_READWRITE, &handle);
    if (err != ESP_OK)
        return err;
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
    if (err == ESP_OK)
        *epoch = previous + 1;
    return err;
}
