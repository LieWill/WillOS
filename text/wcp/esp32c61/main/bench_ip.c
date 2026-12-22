#include "bench.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { PORT = 4688, UDP_ATTEMPTS = 4 };
static uint8_t tx[WILL_WCP_MAX_MESSAGE + 4], rx[WILL_WCP_MAX_MESSAGE + 4];
static EventGroupHandle_t ready;

static void got_ip(void *ctx, esp_event_base_t base, int32_t id, void *data) {
    (void)ctx;
    (void)base;
    (void)id;
    (void)data;
    xEventGroupSetBits(ready, 1);
}

static bool start_wifi(const bench_profile_t *profile, bool server) {
    if (!profile->ssid || !profile->password || strlen(profile->ssid) >= 32 ||
        strlen(profile->password) < 8 || strlen(profile->password) >= 64 ||
        !profile->radio.channel || profile->radio.channel > 13)
        return false;
    if (nvs_flash_init() != ESP_OK || esp_netif_init() != ESP_OK ||
        esp_event_loop_create_default() != ESP_OK)
        return false;
    if (!(server ? esp_netif_create_default_wifi_ap()
                 : esp_netif_create_default_wifi_sta()))
        return false;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK)
        return false;
    wifi_config_t cfg = {0};
    if (server) {
        memcpy(cfg.ap.ssid, profile->ssid, strlen(profile->ssid));
        memcpy(cfg.ap.password, profile->password, strlen(profile->password));
        cfg.ap.channel = profile->radio.channel;
        cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
        cfg.ap.max_connection = 1;
    } else {
        memcpy(cfg.sta.ssid, profile->ssid, strlen(profile->ssid));
        memcpy(cfg.sta.password, profile->password, strlen(profile->password));
        cfg.sta.channel = profile->radio.channel;
        ready = xEventGroupCreate();
        if (!ready || esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                 got_ip, NULL) != ESP_OK)
            return false;
    }
    if (esp_wifi_set_mode(server ? WIFI_MODE_AP : WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(server ? WIFI_IF_AP : WIFI_IF_STA, &cfg) !=
            ESP_OK ||
        esp_wifi_start() != ESP_OK)
        return false;
    if (server)
        return true;
    return esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK &&
           esp_wifi_connect() == ESP_OK &&
           (xEventGroupWaitBits(ready, 1, pdTRUE, pdFALSE,
                                pdMS_TO_TICKS(15000)) &
            1);
}

static bool stream_io(int fd, uint8_t *data, size_t length, bool write) {
    size_t offset = 0;
    while (offset < length) {
        ssize_t n = write ? send(fd, data + offset, length - offset, 0)
                          : recv(fd, data + offset, length - offset, 0);
        if (n <= 0)
            return false;
        offset += (size_t)n;
    }
    return true;
}

static void server_loop(int fd, bool tcp, size_t length) {
    if (tcp) {
        if (listen(fd, 1))
            return;
        for (;;) {
            int conn = accept(fd, NULL, NULL);
            if (conn < 0)
                return;
            while (stream_io(conn, rx, length, false) &&
                   stream_io(conn, rx, length, true))
                ;
            close(conn);
        }
    }
    for (;;) {
        struct sockaddr_in peer;
        socklen_t addr_length = sizeof(peer);
        ssize_t n =
            recvfrom(fd, rx, sizeof(rx), 0, (void *)&peer, &addr_length);
        if (n < 0)
            return;
        if ((size_t)n == length)
            sendto(fd, rx, length, 0, (void *)&peer, addr_length);
    }
}

static bool udp_echo(int fd, size_t length, uint32_t token, unsigned *retries) {
    for (unsigned try = 0; try < UDP_ATTEMPTS; ++try) {
        if (try)
            ++*retries;
        if (send(fd, tx, length, 0) != (ssize_t)length)
            continue;
        int64_t deadline = esp_timer_get_time() + 100000;
        do {
            ssize_t n = recv(fd, rx, sizeof(rx), 0);
            if (n < 0)
                break;
            if ((size_t)n == length && will_wcp_read_le(rx, 4) == token &&
                !memcmp(tx, rx, length))
                return true;
        } while (esp_timer_get_time() < deadline);
    }
    return false;
}

void bench_ip(const bench_profile_t *profile) {
    bool tcp = profile->mode == BENCH_TCP, server = profile->wcp.local_id == 1;
    if ((!tcp && profile->payload > 1400) || !start_wifi(profile, server)) {
        puts("IP test requires a matching isolated AP profile and UDP payload "
             "<= 1400");
        return;
    }
    int fd = socket(AF_INET, tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0)
        return;
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_port = htons(PORT),
                                  .sin_addr.s_addr =
                                      server ? htonl(INADDR_ANY)
                                             : inet_addr("192.168.4.1")};
    size_t length = profile->payload + 4;
    if (server) {
        if (!bind(fd, (void *)&address, sizeof(address)))
            server_loop(fd, tcp, length);
    } else if (!connect(fd, (void *)&address, sizeof(address))) {
        struct timeval interval = {.tv_sec = tcp ? 1 : 0,
                                   .tv_usec = tcp ? 0 : 100000};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &interval,
                       sizeof(interval)) ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &interval,
                       sizeof(interval))) {
            close(fd);
            return;
        }
        for (size_t i = 4; i < length; ++i)
            tx[i] = (uint8_t)(i * 17);
        int64_t deadline =
            esp_timer_get_time() + profile->seconds * INT64_C(1000000);
        unsigned retries = 0;
        for (uint32_t token = 1; esp_timer_get_time() < deadline; ++token) {
            will_wcp_write_le(tx, token, 4);
            int64_t start = esp_timer_get_time();
            bool ok = tcp ? stream_io(fd, tx, length, true) &&
                                stream_io(fd, rx, length, false) &&
                                !memcmp(tx, rx, length)
                          : udp_echo(fd, length, token, &retries);
            printf("sample,%s,%u,1,%" PRIu32 ",%zu,%" PRIi64 ",%s\n",
                   tcp ? "tcp" : "udp", profile->wcp.local_id, token,
                   profile->payload, (esp_timer_get_time() - start) / 1000,
                   ok ? "ok" : "timeout");
            if (!ok && tcp)
                break;
            TickType_t ticks = pdMS_TO_TICKS(profile->interval_ms);
            vTaskDelay(ticks ? ticks : 1);
        }
        printf("ip_retries,%u\ncompute,network_on,%" PRIu64 "\n", retries,
               bench_compute_us());
    }
    close(fd);
}
