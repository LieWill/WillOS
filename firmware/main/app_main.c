#include "esp_log.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "willos/mm/local.h"
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
#include "willos/mm/pair_guard.h"
static uintptr_t transparent_va;
#endif
#include "willos/port/port.h"
#include "willos/runtime/transport.h"

static const char *TAG = "will_runtime";
#if CONFIG_WILL_CODE_FAULT && CONFIG_WILL_CODE_TRAP
static bool code_scope_allowed(void *ctx) {
    return will_runtime_application_task(ctx);
}
#endif

/* Deployment code can override these hooks from another main source file. */
__attribute__((weak)) void
will_app_runtime_configure(will_runtime_config_t *config) {
    (void)config;
}

void will_default_tick(will_runtime_t *runtime);
void will_app_runtime_tick(will_runtime_t *) __attribute__((weak, alias("will_default_tick")));
void will_default_tick(will_runtime_t *runtime) {
    (void)runtime;
}

#if CONFIG_WILL_WCP_ENABLE
#include "willos/net/wcp_espnow.h"
bool will_wcp_load_profile(will_wcp_config_t *, will_wcp_espnow_config_t *);

#if CONFIG_WILL_CLUSTER_ENABLE
#include "cluster_deadlines.h"
#include "esp_timer.h"
#include "willos/kernel/deadline.h"
#include "willos/txn/nvs.h"
#include "willos/telemetry/snapshot.h"
#if CONFIG_WILL_CODE_FAULT && CONFIG_WILL_CODE_TRAP
#include "willos/wcode/fault.h"
#endif

typedef struct {
    will_runtime_t *runtime;
    will_runtime_state_t previous;
    will_cluster_deadlines_t periodic;
} cluster_loop_t;

static void cluster_tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)net;
    cluster_loop_t *loop = ctx;
    will_runtime_update(loop->runtime, now);
    will_runtime_state_t state = will_runtime_state(loop->runtime);
    if (state != loop->previous) {
        ESP_LOGI(TAG, "%s",
                 state == WILL_RUNTIME_ACTIVE ? "ACTIVE" : "SYNCHRONIZING");
        loop->previous = state;
    }
#if CONFIG_WILL_TELEMETRY_PERIOD_MS > 0
    if (will_cluster_due(loop->periodic.telemetry, now)) {
        char csv[512];
        will_telemetry_snapshot_t sample;
        if (will_telemetry_sample(loop->runtime, &sample)) {
            int n = will_telemetry_csv(csv, sizeof(csv), now, &sample);
            if (n > 0 && (size_t)n < sizeof(csv))
                ESP_LOGI(TAG, "%s", csv);
        }
        loop->periodic.telemetry = will_cluster_after(
            esp_timer_get_time() / 1000, CONFIG_WILL_TELEMETRY_PERIOD_MS);
    }
#endif
    if (will_cluster_due(loop->periodic.app, now)) {
        will_app_runtime_tick(loop->runtime);
        /* Leave time for lower-priority tasks even after a slow app hook. */
        uint64_t end = esp_timer_get_time() / 1000;
        loop->periodic.app = will_cluster_after(
            end, will_kernel_tick_period_ms(configTICK_RATE_HZ));
    }
}
#endif

static void run_wcp(void) {
    will_wcp_config_t config;
    will_wcp_espnow_config_t radio;
    if (!will_wcp_load_profile(&config, &radio)) {
        ESP_LOGW(TAG, "Configure firmware/main/wcp_local_profile.h");
        return;
    }
#if CONFIG_WILL_CLUSTER_ENABLE
    if (!will_member_configure_mesh(&config, CONFIG_WILL_MASTER_ID,
                                    CONFIG_WILL_ROSTER)) {
        ESP_LOGE(TAG, "Expected secure peers for all other members");
        return;
    }
#endif
    will_net_profile_t resolved;
    if (!will_net_profile_resolve(&radio.profile, &resolved)) {
        ESP_LOGE(TAG, "Invalid ESP-NOW rate or buffer profile");
        return;
    }
    radio.profile = resolved;
    if ((unsigned)radio.phy_policy > WILL_ESPNOW_PHY_BUSY_LEASE ||
        (radio.custom_rate && radio.phy_policy != WILL_ESPNOW_PHY_PROFILE)) {
        ESP_LOGE(TAG, "Invalid ESP-NOW PHY policy");
        return;
    }
    if (radio.custom_rate) {
        ESP_LOGI(TAG, "ESP-NOW explicit custom rate; pending windows=%u/%u",
                 (unsigned)resolved.control.window, (unsigned)resolved.data.window);
    } else {
        static const char *const mbps[] = {"0", "1", "6", "24", "54", "150", "72.2"};
        will_net_phy_t control = will_net_initial_phy(&resolved, radio.phy_policy);
        will_net_phy_t data = will_net_phy_select(&resolved, WILL_WCP_P1,
            radio.phy_policy, WILL_NET_DEFAULT, false).plane.phy;
        ESP_LOGI(TAG, "ESP-NOW PHY control=%s Mbps data=%s Mbps windows=%u/%u mode=%s",
                 mbps[control], mbps[data], (unsigned)resolved.control.window,
                 (unsigned)resolved.data.window,
                 control == data ? "fixed" : "explicit split");
    }
    /* Only the verified production fixed-rate policy auto-enables credit
     * events. Explicit split/custom/lease and older low-rate profiles keep
     * their old behavior. Generic transport callers are not overridden. */
#if defined(CONFIG_WILL_NET_LEGACY_CREDIT_POLL) && CONFIG_WILL_NET_LEGACY_CREDIT_POLL
    const bool default_credit = false;
#else
    const bool default_credit = true;
#endif
    config.credit_wait = will_net_credit_deployment(&resolved, radio.phy_policy,
        radio.custom_rate, default_credit, config.credit_wait);
#if defined(CONFIG_WILL_NET_MULTI_RTO) && CONFIG_WILL_NET_MULTI_RTO
    config.multi_rto = true;
#endif
#if defined(CONFIG_WILL_NET_PIGGYBACK) && CONFIG_WILL_NET_PIGGYBACK
    config.piggyback = true;
#endif
#if defined(CONFIG_WILL_NET_MULTI_FRAGMENT) && CONFIG_WILL_NET_MULTI_FRAGMENT
    config.multi_fragment = true;
    config.multifrag_policy = CONFIG_WILL_NET_MULTIFRAG_POLICY;
#endif
#if defined(CONFIG_WILL_NET_CONTROL_BUNDLE) && CONFIG_WILL_NET_CONTROL_BUNDLE
    config.control_bundle = true;
#endif
#if defined(CONFIG_WILL_NET_CONTROL_MUX) && CONFIG_WILL_NET_CONTROL_MUX
    config.control_mux = true;
#endif
    /* Keep the existing bounded control-first/FIFO and 4:2:1 P0/P1/P2
     * service policy. Extra ACK queue overtaking and P0-age guard remain
     * independent experiments, unless a deployment explicitly opts in. */
    radio.secure = config.secure;
    radio.peer_count = config.peer_count;
    for (size_t i = 0; i < config.peer_count && i < WILL_WCP_MAX_NODES - 1; ++i)
        radio.peers[i] = config.peers[i];
    config.transport = will_wcp_espnow_transport(&radio);
    if (will_wcp_espnow_next_epoch(config.local_id, &config.epoch) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot reserve WCP boot epoch");
        return;
    }
#if CONFIG_WILL_CLUSTER_ENABLE
    will_runtime_config_t runtime_config = {
        .network = config,
#if CONFIG_WILL_MEMBER_QUORUM
        .quorum = true,
#endif
#if CONFIG_WILL_WDSM_PEER_PAGES
        .peer_pages = true,
#endif
        .master = CONFIG_WILL_MASTER_ID,
        .roster = CONFIG_WILL_ROSTER,
        .page_size = CONFIG_WILL_PAGE_SIZE,
        .job_priority = 3,
        .open_transactions = will_txn_open_nvs,
    };
#if defined(CONFIG_WILL_NET_P2P_TAKEN_ACK) && CONFIG_WILL_NET_P2P_TAKEN_ACK
    /* Automatic TAKEN suppression is a multi-peer policy. Preserve any
     * explicit transport setting in a two-node deployment. */
    if (runtime_config.network.secure && runtime_config.peer_pages &&
        __builtin_popcount((unsigned)runtime_config.roster) >= 3)
        runtime_config.network.p2p_taken_ack = true;
#endif
    will_app_runtime_configure(&runtime_config);
#if defined(CONFIG_WILL_NET_P2P_TAKEN_ACK) && CONFIG_WILL_NET_P2P_TAKEN_ACK
    /* The hook can opt in (including pairs) or out. Validate actual
     * deployment scope before any JOIN capability is offered. */
    runtime_config.network.p2p_taken_ack = runtime_config.network.p2p_taken_ack &&
        runtime_config.network.secure && runtime_config.peer_pages;
#endif
#if CONFIG_WILL_CODE_FAULT && CONFIG_WILL_CODE_TRAP
    /* Production shared-trap profile: a deployment that registers a served
     * manifest uses the guarded loader by default. Keep generic runtime
     * constructors and the software-stub profiles opt-in and independent. */
    will_dthread_registry_t guarded_registry;
    if (runtime_config.pages && runtime_config.offload &&
        runtime_config.offload->serve) {
        guarded_registry = *runtime_config.offload;
        guarded_registry.controlled_fault = true;
        runtime_config.offload = &guarded_registry;
    }
#endif
    /* A deployment hook may supply another transport. Never assume it
     * provides callback-backed credits simply because ESP-NOW did. */
    if (runtime_config.network.credit_wait &&
        (!runtime_config.network.transport.can_send_lane ||
         !runtime_config.network.transport.credit_waiting)) {
        runtime_config.network.credit_wait = false;
        ESP_LOGW(TAG, "Custom transport has no credit event capability; legacy polling");
    }
    ESP_LOGI(TAG, "WCP credit_event=%s multi_rto=%s priority=control+4:2:1",
        runtime_config.network.credit_wait ? "on" : "off",
        runtime_config.network.multi_rto ? "on" : "off");
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
    if(!transparent_va || !runtime_config.peer_pages || runtime_config.fixed_window ||
       !runtime_config.network.secure || runtime_config.page_size!=4096 ||
       (runtime_config.base && runtime_config.base!=transparent_va)) {
        ESP_LOGE(TAG, "Transparent WDSM hook/layout conflict; no backend downgrade");
        return;
    }
    runtime_config.base=transparent_va;
    runtime_config.transparent_peer_pages=true;
#endif
#if CONFIG_WILL_PSRAM_WINDOW
    runtime_config.base = CONFIG_WILL_PSRAM_BASE;
    runtime_config.fixed_window = true;
#endif
    will_runtime_t *runtime = will_runtime_open(&runtime_config);
    if (!runtime) {
        ESP_LOGE(TAG, "Cluster service initialization failed");
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
        ESP_LOGE(TAG, "Transparent layout incompatible or unavailable; retain directory/NVS, disable WILL_WDSM_TRANSPARENT_PAGES on all members to use the prior profile/old store");
#endif
        return;
    }
#if defined(CONFIG_WILL_RUNTIME_OWNER_SELF_WAKE_ELISION) && CONFIG_WILL_RUNTIME_OWNER_SELF_WAKE_ELISION
    if (!will_runtime_set_owner_self_wake_elision(runtime,true))
        ESP_LOGW(TAG,"Owner self-notification elision unavailable; retaining notifications");
#endif
    /* Local peer scheduling is independent of negotiated wire features.
     * The peer-page constructor already initializes receipt wake directly
     * from its Kconfig setting. Neither changes safety or hard deadlines. */
#if defined(CONFIG_WILL_NET_PEER_FAIRNESS) && CONFIG_WILL_NET_PEER_FAIRNESS
    if (!will_wcp_set_peer_fairness(will_runtime_transport(runtime),true))
        ESP_LOGW(TAG,"Peer fairness unavailable; retaining original scheduler");
#endif
#if defined(CONFIG_WILL_NET_SYNC_HEADROOM) && CONFIG_WILL_NET_SYNC_HEADROOM
    /* Set the narrow classification first. Never inadvertently enable broad
     * headroom on an unsupported transport or older startup profile. */
    if (!will_wcp_set_headroom_business_only(will_runtime_transport(runtime),true) ||
        !will_wcp_set_data_headroom(will_runtime_transport(runtime),true)) {
        (void)will_wcp_set_data_headroom(will_runtime_transport(runtime),false);
        ESP_LOGW(TAG,"Synchronization headroom unavailable; normal credit policy");
    }
#endif
#if defined(CONFIG_WILL_WDSM_RECEIPT_DRAIN) && CONFIG_WILL_WDSM_RECEIPT_DRAIN
    if (runtime_config.peer_pages &&
        !will_mem_peer_receipt_drain(will_runtime_memory(runtime),true))
        ESP_LOGW(TAG,"Receipt background drain unavailable; on-demand cleanup");
#endif
    /* Remaining explicit workload-specific developer opt-ins. */
#if defined(CONFIG_WILL_NET_BULK_RTO_FLOOR_40) && CONFIG_WILL_NET_BULK_RTO_FLOOR_40
    if (!will_wcp_set_bulk_rto_floor(will_runtime_transport(runtime),40)) {
        ESP_LOGE(TAG,"Cannot configure long-message RTO floor");
        while (will_runtime_close(runtime) == WILL_ERR_BUSY) vTaskDelay(1);
        return;
    }
#endif
#if defined(CONFIG_WILL_NET_SINGLE_FAST) && CONFIG_WILL_NET_SINGLE_FAST
    if (!will_wcp_set_single_fast(will_runtime_transport(runtime),true)) {
        ESP_LOGE(TAG,"Cannot configure single-ticket fast path");
        while (will_runtime_close(runtime) == WILL_ERR_BUSY) vTaskDelay(1);
        return;
    }
#endif
#if defined(CONFIG_WILL_WDSM_FAULT_EARLY_WAKE) && CONFIG_WILL_WDSM_FAULT_EARLY_WAKE
    if (!will_mem_peer_fault_early_wake(will_runtime_memory(runtime),true)) {
        /* Never weaken PMA or start an unsupported hook. */
        ESP_LOGE(TAG,"Cannot configure controlled early fault wake");
        while (will_runtime_close(runtime) == WILL_ERR_BUSY) vTaskDelay(1);
        return;
    }
#endif
#if CONFIG_WILL_CODE_FAULT && CONFIG_WILL_CODE_TRAP
    /* No application manifest means no code cache access or guard programming.
     * The WCP owner is created before the loader; it will pump requests once
     * the loop below runs. Pulls may only block the separate code worker. */
    if (runtime_config.pages && !will_wcode_faultable()) {
        const will_wcode_loader_config_t loader = {
            .pull = will_runtime_page_pull,
            .planner = will_runtime_page_pull_plan,
            .footer_manifest = runtime_config.footer_manifest,
            .whole_pull = will_runtime_page_pull_whole,
            .scope_allowed = code_scope_allowed,
            .ctx = runtime,
            .io = {.write_quantum = 1024, .bounce_bytes = 1024},
        };
        will_status_t ready = will_wcode_start_configured(runtime_config.pages, &loader);
        if (ready != WILL_OK) {
            ESP_LOGE(TAG, "WCODE guard initialization failed (%d): check SDK, dedicated partitions and page geometry", (int)ready);
            while (will_runtime_close(runtime) == WILL_ERR_BUSY)
                vTaskDelay(1);
            return;
        }
        ESP_LOGI(TAG, "WCODE hardware guard: page=%u VA=0x%08x", (unsigned)WILL_CODE_SIZE, (unsigned)WILL_CODE_BASE);
    }
#endif
    cluster_loop_t loop = {
        .runtime = runtime,
        .previous = WILL_RUNTIME_SYNCHRONIZING,
        .periodic = will_cluster_deadlines_init(will_app_runtime_tick != will_default_tick,
                                               CONFIG_WILL_TELEMETRY_PERIOD_MS > 0),
    };
    ESP_LOGI(TAG, "SYNCHRONIZING");
    while (will_wcp_espnow_until(will_runtime_transport(runtime), cluster_tick,
                                 &loop, will_cluster_deadline(
                                     loop.periodic, will_runtime_prepare_wait(runtime))))
        ;
    will_status_t closed;
    do {
        closed = will_runtime_close(runtime);
        if (closed == WILL_ERR_BUSY)
            vTaskDelay(1);
    } while (closed == WILL_ERR_BUSY);
    if (closed != WILL_OK)
        ESP_LOGE(TAG, "Cluster shutdown failed (%d)", (int)closed);
#else
    ESP_LOGI(TAG, "WCP credit_event=%s multi_rto=%s priority=control+4:2:1",
        config.credit_wait ? "on" : "off", config.multi_rto ? "on" : "off");
    will_wcp_t *wcp = will_wcp_create(&config);
    if (wcp && will_wcp_start(wcp) == WILL_WCP_OK)
        while (will_wcp_espnow_step(wcp, NULL, NULL))
            ;
    will_wcp_destroy(wcp);
#endif
    ESP_LOGE(TAG, "WCP transport stopped");
}

static void wcp_task(void *ctx) {
    (void)ctx;
    if (!esp_ptr_internal(&ctx))
        abort();
    run_wcp();
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
    if(!will_pair_guard_cancel_prepare())
        ESP_LOGE(TAG,"Transparent backing remains fenced; restart required");
#endif
    vTaskDelete(NULL);
}
#endif

void app_main(void) {
    /* Check both the main stack and the dedicated pool before startup. */
    void *slot = will_local_alloc(1);
    if (!slot || !esp_ptr_internal(slot) || !esp_ptr_internal(&slot) ||
        !will_local_free(slot)) {
        ESP_LOGE(TAG, "Private heap unavailable");
        return;
    }
    will_port_info_t info;
    if (will_port_info(&info) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read platform information");
        return;
    }
    ESP_LOGI(TAG,
             "cores=%u revision=%u flash=%lu internal_heap=%zu psram_heap=%zu",
             (unsigned)info.cores, (unsigned)info.revision,
             (unsigned long)info.flash_bytes, info.internal_heap_bytes,
             info.psram_heap_bytes);
#if CONFIG_WILL_WCP_ENABLE
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
    const uintptr_t expected=CONFIG_WILL_WDSM_TRANSPARENT_BASE;
    if(!expected || expected%(1024u*1024u)){
        ESP_LOGE(TAG,"Invalid transparent WDSM common VA");
        return;
    }
    transparent_va=will_pair_guard_prepare_range();
    if(!transparent_va || transparent_va!=expected){
        ESP_LOGE(TAG,"Transparent WDSM common VA mismatch: reserved=0x%08lx expected=0x%08lx; no fallback, directory untouched",
                 (unsigned long)transparent_va,(unsigned long)expected);
        if(!will_pair_guard_cancel_prepare())abort();
        return;
    }
    ESP_LOGI(TAG,"Transparent WDSM ready VA=0x%08lx bytes=1048576 pages=256",
             (unsigned long)transparent_va);
#endif
    if (xTaskCreate(wcp_task, "wcp", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Cannot create WCP task");
#if CONFIG_WILL_WDSM_TRANSPARENT_PAGES
        if(!will_pair_guard_cancel_prepare())abort();
#endif
    }
#else
    will_runtime_t *runtime = will_runtime_open(NULL);
    if (!runtime) {
        ESP_LOGE(TAG, "Local service initialization failed");
        return;
    }
    ESP_LOGI(TAG, "LOCAL");
    for (;;) {
        will_app_runtime_tick(runtime);
        vTaskDelay(pdMS_TO_TICKS(20) + 1);
    }
#endif
}
