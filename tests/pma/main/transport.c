#include <stdint.h>
/* Real WCP and WDSM endpoints on one CPU. Only the radio is looped back. */
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "willos/idf_crypto.h"
#else
#include <openssl/hmac.h>
#define CONFIG_WILL_PSRAM_BASE 0x42080000
static int64_t simulated_us = 5700000;
static int64_t esp_timer_get_time(void) { return simulated_us; }
#endif
#include "willos/mmu/window.h"
#include "willos/wdsm/memory.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifdef CONFIG_WILL_PMA_BUDDY
enum { PAGE_BYTES = 65536, OBJECT = 8192 };
#else
enum { PAGE_BYTES = 262144, OBJECT = 8192 };
#endif
typedef struct {
    uint8_t id;
    will_wcp_t *net;
    will_txn_t *txn;
    will_gaddr_space_t *dir;
    will_wdsm_memory_t *memory;
} endpoint_t;
static endpoint_t nodes[3];
static struct {
    uint8_t data[WILL_WCP_MAX_FRAME];
    size_t length;
    uint8_t from;
} packet;
static unsigned done_count;
static will_mem_ref_t ref;
#ifdef ESP_PLATFORM
static atomic_bool pinned_done;
#endif

static will_wcp_status_t open_link(void *ctx, size_t *limit) {
    (void)ctx;
    *limit = WILL_WCP_MAX_FRAME;
    return WILL_WCP_OK;
}
static void close_link(void *ctx) { (void)ctx; }
static bool can_send(void *ctx) { (void)ctx; return !packet.length; }
static bool authenticate(void *ctx, const uint8_t *key, size_t keylen, const uint8_t *data,
                         size_t n, uint8_t digest[32]) {
    (void)ctx;
#ifdef ESP_PLATFORM
    return will_hmac_sha256(key, keylen, data, n, digest);
#else
    return HMAC(EVP_sha256(), key, keylen, data, n, digest, NULL) != NULL;
#endif
}
static will_wcp_status_t send_frame(void *ctx, const uint8_t mac[6], const uint8_t *data,
                                    size_t n) {
    if (packet.length)
        return WILL_WCP_BUSY;
    packet.from = ((endpoint_t *)ctx)->id;
    assert(n <= sizeof(packet.data) && mac[5] == 3 - packet.from);
    memcpy(packet.data, data, n);
    packet.length = n;
    return WILL_WCP_OK;
}
static void start(uint8_t id) {
    endpoint_t *e = &nodes[id];
    e->id = id;
    will_wcp_config_t config = {
        .local_id = id,
        .secure = true,
        .epoch = 1,
        .peer_count = 1,
        .transport = {.open = open_link,
                      .close = close_link,
                      .send = send_frame,
                      .can_send = can_send,
                      .hmac = authenticate,
                      .ctx = e},
        .peers = {
            {.id = 3 - id, .encrypted = true, .lmk = {12}, .mac = {2, 0, 0, 0, 0, 3 - id}}}};
    assert(will_member_configure_mesh(&config, 1, 3));
    e->net = will_wcp_create(&config);
    assert(e->net && will_wcp_start(e->net) == WILL_WCP_OK);
    will_txn_config_t tx = {.master = 1, .roster = 3};
    e->txn = will_txn_create(e->net, &tx);
    assert(e->txn);
    e->dir = will_gaddr_create(e->net, e->txn, CONFIG_WILL_PSRAM_BASE, PAGE_BYTES);
    assert(e->dir);
    e->memory = will_wdsm_memory_create(e->net, e->txn, e->dir);
    assert(e->memory);
}
static void poll_nodes(void) {
    uint64_t now = esp_timer_get_time() / 1000;
    for (unsigned id = 1; id <= 2; ++id) {
        endpoint_t *e = &nodes[id];
        will_wcp_poll(e->net, now);
        will_txn_poll(e->txn, now);
        will_gaddr_poll(e->dir, now);
        will_wdsm_memory_poll(e->memory, now);
        if (packet.length) {
            uint8_t mac[] = {2, 0, 0, 0, 0, packet.from};
            will_wcp_receive(nodes[3 - packet.from].net, mac, packet.data, packet.length);
            packet.length = 0;
        }
    }
#ifdef ESP_PLATFORM
    vTaskDelay(1);
#else
    simulated_us += 10000;
#endif
}
static void complete(will_status_t result, will_page_id_t page, void *ctx) {
    (void)ctx;
    printf("PMA transport step=%u result=%d page=%u txn=%d/%d\n",
           done_count + 1, result, (unsigned)page,
           will_txn_state(nodes[1].txn), will_txn_state(nodes[2].txn));
#ifdef CONFIG_WILL_PMA_BUDDY
    assert(result == WILL_OK);
#else
    assert(result == WILL_OK && !page);
#endif
    done_count++;
}
static void await_commit(unsigned count) {
    int64_t end = esp_timer_get_time() + 5000000;
    while (done_count < count || !will_txn_ready(nodes[1].txn)) {
        assert(esp_timer_get_time() < end);
        poll_nodes();
    }
    assert(done_count == count);
}
#ifdef ESP_PLATFORM
static void fill(void *data, uint32_t n, void *ctx) {
    assert(n == OBJECT);
    for (unsigned i = 0; i < n; ++i)
        ((uint8_t *)data)[i] = i * 13 + 7;
}
static void pin_worker(void *ctx) {
    assert(will_vmem_run_pinned(nodes[1].memory, ref, 3000, fill, NULL) == WILL_OK);
    pinned_done = true;
    vTaskDelete(NULL);
}
#endif
#ifdef CONFIG_WILL_PMA_BUDDY
#include "buddy_workload.inc"
#endif
void test_pma_transport(void) {
    start(1);
    assert(will_mem_enable_window(nodes[1].memory));
    start(2);
    await_commit(0);
    assert(will_mem_alloc(nodes[1].memory, OBJECT, &ref, 3000, complete, NULL) == WILL_OK);
    await_commit(1);
#ifdef ESP_PLATFORM
    assert(xTaskCreate(pin_worker, "pin", 4096, NULL, 3, NULL) == pdPASS);
    while (!pinned_done)
        poll_nodes();
    int64_t start_us = esp_timer_get_time();
    assert(will_mem_acquire(nodes[2].memory, ref, 3000, complete, NULL) == WILL_OK);
    await_commit(2);
    int64_t elapsed = esp_timer_get_time() - start_us;
    uint8_t block[256];
    for (unsigned i = 0; i < OBJECT; i += sizeof(block)) {
        assert(will_mem_read(nodes[2].memory, ref, i, block, sizeof(block)) == WILL_OK);
        for (unsigned j = 0; j < sizeof(block); ++j)
            assert(block[j] == (uint8_t)((i + j) * 13 + 7));
    }
    will_wdsm_stats_t stats;
    int64_t scrub_limit = esp_timer_get_time() + 3000000;
    while (esp_timer_get_time() < scrub_limit) {
        will_wdsm_stats(nodes[1].memory, &stats);
        if (stats.scrubbed_bytes == PAGE_BYTES)
            break;
        size_t progress = stats.scrubbed_bytes;
        poll_nodes();
        will_wdsm_stats(nodes[1].memory, &stats);
        assert(stats.scrubbed_bytes == progress || stats.scrubbed_bytes == progress + 16384);
    }
    assert(stats.scrubbed_bytes == PAGE_BYTES && stats.migration_batches == 2);
#ifdef CONFIG_WILL_PMA_BUDDY
    assert(!will_pma_stats().resident);
    run_worker(NULL);
    done_count++;
#else
    assert(will_mem_acquire(nodes[1].memory, ref, 3000, complete, NULL) == WILL_OK);
#endif
    await_commit(3);
    for (unsigned i = 0; i < OBJECT; i += sizeof(block)) {
        assert(will_mem_read(nodes[1].memory, ref, i, block, sizeof(block)) == WILL_OK);
        for (unsigned j = 0; j < sizeof(block); ++j)
            assert(block[j] == (uint8_t)((i + j) * 13 + 7));
    }
#ifdef CONFIG_WILL_PMA_BUDDY
    pressure();
#endif
    printf("PMA transport PASS elapsed_us=%lld scrub=%llu peak=%lu gap_ms=%lu\n",
           (long long)elapsed, stats.scrubbed_bytes, (unsigned long)will_pma_peak_cycles(),
           (unsigned long)stats.max_service_gap_ms);
#endif
    for (unsigned id = 1; id <= 2; ++id) {
        will_wdsm_memory_destroy(nodes[id].memory);
        will_gaddr_destroy(nodes[id].dir);
        will_txn_destroy(nodes[id].txn);
        will_wcp_destroy(nodes[id].net);
    }
}
