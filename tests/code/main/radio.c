#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pair.h"
#include "sdkconfig.h"
#include "willos/net/wcp_espnow.h"
#include "willos/runtime/transport.h"
#include "willos/wcode/fault.h"
#include <stdio.h>
#include <string.h>
extern const will_code_manifest_t will_pages;
#ifdef CONFIG_IDF_TARGET_ESP32C61
#define NODE 1
static TaskHandle_t task;
extern const uint8_t local[] asm("_binary_page_1_bin_start");
static bool offline;
static will_status_t fetch(void *arg, const will_code_page_t *p, unsigned off,
                           void *dst, unsigned n) {
    if (offline)
        return WILL_ERR_OFFLINE;
    will_status_t rc = will_runtime_page_pull(arg, p, off, dst, n);
    printf("source,node=%u,offset=%u,n=%u,status=%d\n", p->unit.provider, off,
           n, rc);
    return rc;
}
static will_status_t fetch_begin(void *arg, const will_code_page_t *p,
                                 unsigned off, void *dst, unsigned n) {
    if (offline) return WILL_ERR_OFFLINE;
    return will_runtime_page_pull_async.begin(arg, p, off, dst, n);
}
static will_status_t fetch_finish(void *arg) {
    return will_runtime_page_pull_async.finish(arg);
}
static const will_code_pull_async_t fetch_async = {
    .begin = fetch_begin, .finish = fetch_finish,
};
static void worker(void *arg) {
    will_status_t rc = will_wcode_start_with_pipeline(&will_pages, fetch, arg,
        will_runtime_page_pull_batch, &fetch_async);
    printf("init=%d\n", rc);
    if (!rc) {
        uint32_t check = 0;
        offline = true;
        will_status_t cached = will_wcode_run(100, 1, 21, 0, 0, &check);
        offline = false;
        printf("cache_only,status=%d,value=%lu\n", cached,
               (unsigned long)check);
        if (cached == WILL_ERR_OFFLINE) {
            if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000)))
                rc = WILL_ERR_TIMEOUT;
        } else if (cached || check != 43)
            rc = WILL_ERR_IO;
    }
    for (unsigned i = 0; !rc && i < 10; i++) {
        uint32_t value = 0;
        int64_t t = esp_timer_get_time();
        rc = will_wcode_run(100, 1, 21, 0, 0, &value);
        will_code_stats_t st = will_wcode_fault_stats();
        printf("radio,run=%u,status=%d,value=%lu,us=%lld,faults=%llu,source_"
               "bytes=%llu,flash=%llu\n",
               i, rc, (unsigned long)value,
               (long long)(esp_timer_get_time() - t), st.faults, st.bytes,
               st.flash_hits);
        if (value != 43 || rc) {
            rc = WILL_ERR_IO;
            break;
        }
        if (i == 9)
            puts("WCODE radio PASS");
    }
#ifdef CONFIG_WILL_CODE_TRAP
    if (!rc) {
        const int64_t start = esp_timer_get_time();
        int64_t report = start;
        unsigned calls = 0;
        will_code_stats_t base = will_wcode_fault_stats();
        while (esp_timer_get_time() - start < 1800000000LL) {
            uint32_t result = 0;
            rc = will_wcode_run(100, 1, 21, 0, 0, &result);
            will_code_stats_t st = will_wcode_fault_stats();
            if (rc || result != 43 || st.faults != base.faults ||
                st.bytes != base.bytes || st.erases != base.erases) {
                printf("soak FAIL calls=%u status=%d result=%lu\n", calls, rc, (unsigned long)result);
                rc = WILL_ERR_IO;
                break;
            }
            calls++;
            int64_t now = esp_timer_get_time();
            if (now >= report) {
                printf("soak sec=%lld calls=%u heap=%u largest=%u stack=%u\n",
                    (long long)((now-start)/1000000),calls,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                    (unsigned)uxTaskGetStackHighWaterMark(NULL));
                report = now + 30000000;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!rc) printf("soak PASS calls=%u us=%lld\n",calls,
                        (long long)(esp_timer_get_time()-start));
    }
#endif
    puts("WCODE worker finished");
    for (;;)
        vTaskDelay(portMAX_DELAY);
}
#else
#define NODE 2
extern const uint8_t local[] asm("_binary_page_2_bin_start");
#endif
static void tick(will_wcp_t *w, uint64_t now, void *ctx) {
    (void)w;
    will_runtime_update(ctx, now);
    static bool ready;
    if (!ready && will_runtime_state(ctx) == WILL_RUNTIME_ACTIVE) {
        puts("WCODE active");
        ready = true;
#ifdef CONFIG_IDF_TARGET_ESP32C61
        xTaskNotifyGive(task);
#endif
    }
}
void app_main(void) {
    will_wcp_peer_t peer = {.id = 3 - NODE, .encrypted = true};
    memcpy(peer.mac, NODE == 1 ? s3 : c61, 6);
    memcpy(peer.lmk, link_key, 16);
    will_wcp_espnow_config_t radio = {
        .channel = 6, .secure = true, .peer_count = 1};
    memcpy(radio.pmk, primary_key, 16);
    radio.peers[0] = peer;
    will_runtime_code_t image = {NODE, local,
                                 will_pages.pages[NODE - 1].unit.byte_size};
    will_runtime_config_t config = {.network = {.local_id = NODE,
                                                .secure = true,
                                                .heartbeat_ms = 500,
                                                .peer_count = 1,
                                                .time_reference = 1,
                                                .slot_count = 2,
                                                .slot_ms = 20},
                                    .master = 1,
                                    .roster = 3,
                                    .base = 0x10000000,
                                    .page_size = 4096,
                                    .job_priority = 4,
                                    .pages = &will_pages,
                                    .images = &image,
                                    .image_count = 1};
    config.network.peers[0] = peer;
    config.network.transport = will_wcp_espnow_transport(&radio);
    ESP_ERROR_CHECK(will_wcp_espnow_next_epoch(NODE, &config.network.epoch));
    will_runtime_t *r = will_runtime_open(&config);
    if (!r) {
        puts("runtime failed");
        return;
    }
#ifdef CONFIG_IDF_TARGET_ESP32C61
    if (xTaskCreate(worker, "code", 16384, r, 4, &task) != pdPASS) {
        puts("worker failed");
        return;
    }
#endif
    while (will_wcp_espnow_until(will_runtime_transport(r), tick, r, will_runtime_deadline_ms(r))) {
    }
}
