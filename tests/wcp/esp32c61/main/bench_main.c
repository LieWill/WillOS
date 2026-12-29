#include "bench.h"
#include "cluster.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "runtime_probe.h"
#include "willos/idf_crypto.h"
#include "selftest.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* Exercise the same ESP-IDF crypto wrapper as the deployed network before
 * the selftest joins the radio network. A failed provider or algorithm
 * configuration must not silently degrade authenticated operation. */
static bool crypto_known_answers(void) {
    static const uint8_t sha_expected[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    /* RFC 4231 HMAC-SHA-256 test case 1. */
    static const uint8_t hmac_expected[32] = {
        0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53,
        0x5c, 0xa8, 0xaf, 0xce, 0xaf, 0x0b, 0xf1, 0x2b,
        0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7,
        0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7,
    };
    uint8_t digest[32], key[20];
    memset(key, 0x0b, sizeof(key));
    return will_sha256("abc", 3, digest) &&
           !memcmp(digest, sha_expected, sizeof(digest)) &&
           will_hmac_sha256(key, sizeof(key), (const uint8_t *)"Hi There", 8,
                            digest) &&
           !memcmp(digest, hmac_expected, sizeof(digest));
}

static const unsigned compute_iterations = 100000;
static volatile uint32_t compute_result;
uint64_t bench_compute_us(void) {
    uint32_t value = 7;
    int64_t start = esp_timer_get_time();
    for (unsigned i = 0; i < compute_iterations; ++i)
        value = value * 1664525u + 1013904223u + i;
    compute_result = value;
    return esp_timer_get_time() - start;
}

typedef struct {
    const bench_profile_t *profile;
    uint64_t start, next, sent_at, replies, retries, next_stats;
    uint32_t sequence;
    size_t peer;
    bool pending;
    uint8_t data[WILL_WCP_MAX_MESSAGE];
} bench_t;
static bench_t bench;

static bool echo(will_wcp_t *wcp, const will_wcp_message_t *msg, void *ctx) {
    bench_t *b = ctx;
    if (msg->type == WILL_WCP_ECHO_REPLY) {
        if (!b->pending || msg->transaction != b->sequence ||
            msg->length != b->profile->payload ||
            memcmp(msg->data, b->data, msg->length))
            return false;
        uint64_t now = esp_timer_get_time() / 1000;
        b->pending = false;
        ++b->replies;
        printf("sample,wcp,%u,%u,%" PRIu32 ",%zu,%" PRIu64 ",ok\n",
               b->profile->wcp.local_id, msg->peer, b->sequence, msg->length,
               now - b->sent_at);
        return true;
    }
    will_wcp_options_t opt = {
        .priority = b->profile->same_priority
                        ? WILL_WCP_P1
                        : (msg->length > 250 ? WILL_WCP_P2 : WILL_WCP_P0),
        .reliable = !b->profile->link_only,
        .transaction = msg->transaction,
    };
    return will_wcp_send(wcp, msg->peer, WILL_WCP_ECHO_REPLY, msg->data,
                         msg->length, &opt, NULL, NULL, NULL) == WILL_WCP_OK;
}

static void cpu_dump(void) {
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    static TaskStatus_t tasks[40];
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t count =
        uxTaskGetSystemState(tasks, sizeof(tasks) / sizeof(tasks[0]), &total);
    for (UBaseType_t i = 0; i < count; ++i)
        printf("cpu,%s,%" PRIu64 ",%" PRIu64 "\n", tasks[i].pcTaskName,
               (uint64_t)tasks[i].ulRunTimeCounter, (uint64_t)total);
#endif
}

static void tick(will_wcp_t *wcp, uint64_t now, void *ctx) {
    bench_t *b = ctx;
    const bench_profile_t *p = b->profile;
    if (!b->start)
        b->start = now;
    if (b->pending && now - b->sent_at > 3000) {
        b->pending = false;
        printf("sample,wcp,%u,%u,%" PRIu32 ",%zu,0,timeout\n", p->wcp.local_id,
               p->wcp.peers[b->peer].id, b->sequence, p->payload);
    }
    if (!b->pending && now >= b->next &&
        now - b->start < 1000ull * p->seconds && p->wcp.peer_count &&
        (p->all_send || p->wcp.local_id == 1)) {
        b->peer = (b->peer + 1) % p->wcp.peer_count;
        uint8_t dst = p->wcp.peers[b->peer].id;
        will_wcp_options_t opt = {
            .priority = p->same_priority
                            ? WILL_WCP_P1
                            : (p->payload > 250 ? WILL_WCP_P2 : WILL_WCP_P0),
            .reliable = !p->link_only,
            .transaction = ++b->sequence};
        if (will_wcp_send(wcp, dst, WILL_WCP_ECHO, b->data, p->payload, &opt,
                          NULL, NULL, NULL) == WILL_WCP_OK) {
            b->pending = true;
            b->sent_at = now;
        }
        b->next = now + p->interval_ms;
    }
    if (now >= b->next_stats) {
        b->next_stats = now + 5000;
        will_wcp_stats_t s;
        will_wcp_stats(wcp, &s);
        uint64_t average = s.rtt_count ? s.rtt_total_ms / s.rtt_count : 0;
        printf("stats,wcp,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32
               ",%" PRIu32 ",%" PRIu64 ",%" PRIu32 ",%" PRIu64 "\n",
               p->wcp.local_id, b->replies, s.tx_bytes, s.rx_bytes, s.retries,
               s.timeouts, s.mac_failed, average, s.rtt_p50_ms, s.rtt_p95_ms,
               s.rtt_p99_ms, s.rtt_max_ms, s.reassembly_peak,
               s.queue_max_wait_ms[0]);
        printf("compute,network_on,%" PRIu64 "\n", bench_compute_us());
        cpu_dump();
    }
}

#ifdef CONFIG_WILL_TEST_MANUAL_START
static void wait_test_command(void) {
    static const char expected[] = "RUN";
    unsigned matched = 0;
    bool invalid = false;
    puts("will_test,await_run");
    for (;;) {
        int c = getchar();
        if (c == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(25));
        } else if (c == '\r' || c == '\n') {
            if (!invalid && matched == sizeof(expected) - 1) break;
            matched = 0;
            invalid = false;
        } else if (!invalid && matched < sizeof(expected) - 1 &&
                   c == expected[matched]) {
            ++matched;
        } else invalid = true;
    }
    puts("will_test,run");
}
#endif

void app_main(void) {
    static bench_profile_t profile;
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK)
        printf("sta_mac," MACSTR "\n", MAC2STR(mac));
    bool configured = bench_profile(&profile);
    if (!configured || profile.mode == BENCH_SELFTEST) {
        bool crypto_ok = crypto_known_answers();
        printf("selftest,crypto,%s\n", crypto_ok ? "PASS" : "FAIL");
        if (!crypto_ok)
            return;
    }
    if (!configured) {
        puts(
            "Copy and edit wcp_local_profile.h.example; no radio was started.");
        return;
    }
#ifdef CONFIG_WILL_TEST_MANUAL_START
    wait_test_command();
#endif
#ifdef CONFIG_WILL_TEST_FLASH_AB
    /* Offline probe must not reserve a WCP epoch in NVS or initialize radio.
     * Only the dedicated benchmark test payload slot may be erased/written. */
    if (profile.mode != BENCH_RUNTIME ||
        (profile.wcp.local_id != 1 && profile.wcp.local_id != 2)) {
        puts("perf,FAIL,offline_profile");
        return;
    }
    bench_runtime(&profile);
    return;
#endif
    if (profile.mode != BENCH_SELFTEST && profile.mode != BENCH_CLUSTER &&
        profile.mode != BENCH_RUNTIME &&
        (!profile.payload || profile.payload > WILL_WCP_MAX_MESSAGE ||
         !profile.interval_ms || !profile.seconds ||
         (profile.link_only && profile.payload > 150))) {
        puts("Invalid benchmark payload, interval, or duration");
        return;
    }
    printf("compute,network_off,%" PRIu64 "\n", bench_compute_us());
    if (profile.mode == BENCH_TCP || profile.mode == BENCH_UDP) {
        bench_ip(&profile);
        return;
    }
    will_wcp_config_t *cfg = &profile.wcp;
    if ((profile.mode == BENCH_CLUSTER || profile.mode == BENCH_RUNTIME) &&
        !will_member_configure_mesh(cfg, profile.master, profile.roster)) {
        printf("cluster,result,%u,FAIL,invalid_mesh_profile\n", cfg->local_id);
        return;
    }
    will_wcp_espnow_config_t *radio = &profile.radio;
#ifdef CONFIG_WILL_TEST_WCP_POLICY
    /* Historical A/B probes intentionally use the legacy layered 6/24
     * profile and original credit windows, even when production is fixed HT20.
     * Require explicit test config rather than silently changing baseline. */
    will_net_profile_t baseline;
    if (radio->custom_rate || radio->phy_policy != WILL_ESPNOW_PHY_PROFILE ||
        !will_net_profile_resolve(&radio->profile, &baseline) ||
        baseline.control.phy != WILL_NET_11G_6M || baseline.data.phy != WILL_NET_11G_24M ||
        baseline.control.window != 2 || baseline.data.window != 4) {
        puts("will_wcp_v1,FAIL,explicit_legacy_6_24_profile_required");
        return;
    }
    radio->profile = baseline;
    /* A/B candidates own their exact local policy transitions. In particular
     * never let the new production credit-event default or a private test
     * profile pre-enable a candidate at the initial JOIN. */
    cfg->credit_wait = false;
    cfg->multi_rto = false;
#if defined(CONFIG_WILL_TEST_WCP_RELIABILITY_POLICY) || defined(CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK)
    /* Previous A/B rates remain distinct for diagnostics, but all actual
     * submissions, including initial JOIN, use the fixed data (24M) rate. */
    radio->phy_policy = WILL_ESPNOW_PHY_FIXED_DATA;
    printf("will_wcp_v1,setup,role=%u,control_phy=%u,data_phy=%u,control_window=%u,data_window=%u,initial_phy=%u\n",
           (unsigned)cfg->local_id, (unsigned)baseline.control.phy, (unsigned)baseline.data.phy,
           (unsigned)baseline.control.window, (unsigned)baseline.data.window,
           (unsigned)radio->phy_policy);
#endif
#endif
    if (cfg->peer_count > WILL_WCP_MAX_NODES - 1)
        return;
    radio->secure = cfg->secure;
    radio->peer_count = cfg->peer_count;
    memcpy(radio->peers, cfg->peers, sizeof(radio->peers));
    cfg->transport = will_wcp_espnow_transport(radio);
    if (will_wcp_espnow_next_epoch(cfg->local_id, &cfg->epoch) != ESP_OK) {
        puts("Cannot reserve boot epoch");
        return;
    }
    if (profile.mode == BENCH_RUNTIME) {
        bench_runtime(&profile);
        return;
    }
    if (profile.mode == BENCH_SELFTEST) {
        static will_wcp_selftest_t test;
        if (!will_wcp_selftest_configure(&test, cfg))
            return;
        will_wcp_t *wcp = will_wcp_create(cfg);
        if (will_wcp_selftest_attach(&test, wcp) &&
            will_wcp_start(wcp) == WILL_WCP_OK) {
            while (will_wcp_espnow_step(wcp, will_wcp_selftest_tick, &test))
                ;
            puts("selftest,transport_stopped");
        }
        will_wcp_selftest_fault(&test, "transport_start_or_runtime");
        will_wcp_destroy(wcp);
        return;
    }
    will_wcp_t *wcp = will_wcp_create(cfg);
    if (profile.mode == BENCH_CLUSTER) {
        cluster_test_t test;
        if (cluster_init(&test, wcp, profile.master, profile.roster) &&
            will_wcp_start(wcp) == WILL_WCP_OK) {
            while (will_wcp_espnow_step(wcp, cluster_tick, &test))
                ;
        }
        if (!test.finished)
            printf("cluster,result,%u,FAIL,transport\n", cfg->local_id);
        cluster_destroy(&test);
        will_wcp_destroy(wcp);
        return;
    }
    bench.profile = &profile;
    for (size_t i = 0; i < sizeof(bench.data); ++i)
        bench.data[i] = (uint8_t)(i * 17);
    if (wcp && will_wcp_register(wcp, WILL_WCP_ECHO, echo, &bench) &&
        will_wcp_register(wcp, WILL_WCP_ECHO_REPLY, echo, &bench) &&
        will_wcp_start(wcp) == WILL_WCP_OK) {
        while (will_wcp_espnow_step(wcp, tick, &bench))
            ;
    }
    puts("WCP benchmark stopped");
    will_wcp_destroy(wcp);
}
