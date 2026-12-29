#include "willos/kernel/deadline.h"
#include "willos/net/profile.h"
#include "../../firmware/main/cluster_deadlines.h"

static void test_legacy_cluster_ticks(void) {
    const uint32_t hz = 100;
    const uint32_t period = will_kernel_tick_period_ms(hz);
    will_cluster_deadlines_t periodic = will_cluster_deadlines_init(true, false);
    uint64_t now = 100;
    unsigned app_calls = 0, worker_ticks = 0;
    /* Idle, single-core model: the low-priority worker can run only while
     * the high-priority owner blocks on an empty receive queue. */
    for (unsigned i = 0; i < 10; ++i) {
        uint64_t deadline = will_cluster_deadline(periodic, UINT64_MAX);
        uint32_t wait = will_kernel_wait_ticks(now, deadline, hz);
        worker_ticks += wait;
        now += ((uint64_t)wait * 1000) / hz;
        if (will_cluster_due(periodic.app, now)) {
            ++app_calls;
            periodic.app = will_cluster_after(now, period);
        }
    }
    assert(app_calls == 10 && worker_ticks == 9);
    assert(will_kernel_wait_ticks(now, 0, hz) == 0); /* prior legacy path */

    /* Genuine runtime readiness still wins without running the early hook. */
    ++now;
    assert(!will_cluster_due(periodic.app, now));
    assert(will_kernel_wait_ticks(now, will_cluster_deadline(periodic, 0), hz) == 0);
    periodic = will_cluster_deadlines_init(false, true);
    assert(!will_cluster_due(periodic.app, now));
    assert(will_cluster_due(periodic.telemetry, now));
    periodic.telemetry = will_cluster_after(now, 1000);
    assert(will_cluster_deadline(periodic, UINT64_MAX) == now + 1000);
    assert(will_cluster_after(UINT64_MAX - 1, 2) == UINT64_MAX);
}

static void test_profile(void) {
    test_legacy_cluster_ticks();
    will_net_profile_t requested = {0}, resolved;
    assert(will_net_profile_resolve(&requested, &resolved));
    assert(resolved.control.phy == WILL_NET_HT20_72M2 && resolved.control.window == 2);
    assert(resolved.data.phy == WILL_NET_HT20_72M2 && resolved.data.window == 4);
    assert(resolved.rx_depth == 16 && resolved.timeout_ms == 1000);
    /* The production zero profile configures the peer once at HT20 72.2 Mbps;
     * control, data, feedback and renewed sessions never require a lane
     * rate switch. The rate selector preserves exactly 2/4 credits. */
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_PROFILE)==WILL_NET_HT20_72M2);
    assert(will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,true,false));
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,false,false));
    assert(will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,false,true));
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,true,true,true));
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_BUSY_LEASE,false,true,true));

    for (unsigned lane=WILL_WCP_P0;lane<=WILL_WCP_P2;++lane) {
        will_net_phy_choice_t z=will_net_phy_select(&resolved,lane,WILL_ESPNOW_PHY_PROFILE,WILL_NET_HT20_72M2,true);
        assert(z.plane.phy==WILL_NET_HT20_72M2 && !z.reused && z.plane.window==(lane==WILL_WCP_P0?2:4));
    }
    /* Explicit low/custom profile values keep their old API contract;
     * fixed-mode initial rate equals the effective control selection. */
    requested.control.phy=WILL_NET_11G_6M;
    assert(will_net_profile_resolve(&requested,&resolved));
    assert(resolved.control.phy==WILL_NET_11G_6M && resolved.data.phy==WILL_NET_HT20_72M2);
    /* Both explicit values retain the historical 6/24 profile. */
    requested.data.phy=WILL_NET_11G_24M;
    assert(will_net_profile_resolve(&requested,&resolved));
    assert(resolved.control.phy==WILL_NET_11G_6M && resolved.data.phy==WILL_NET_11G_24M);
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_PROFILE)==WILL_NET_11G_6M);
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_FIXED_CONTROL)==WILL_NET_11G_6M);
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_FIXED_DATA)==WILL_NET_11G_24M);
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_BUSY_LEASE)==WILL_NET_11G_6M);
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,true,true));
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_FIXED_CONTROL,false,true,false));
    assert(will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_FIXED_CONTROL,false,false,true));
    assert(will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_FIXED_DATA,false,true,false));
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_BUSY_LEASE,false,true,true));

    for (unsigned mode = WILL_ESPNOW_PHY_PROFILE; mode <= WILL_ESPNOW_PHY_BUSY_LEASE; ++mode) {
        for (unsigned lane = WILL_WCP_P0; lane <= WILL_WCP_P2; ++lane) {
            will_net_phy_choice_t z = will_net_phy_select(&resolved,lane,mode,WILL_NET_11G_24M,false);
            assert(z.plane.window == (lane == WILL_WCP_P0 ? 2 : 4));
            assert(!z.reused);
            assert(z.plane.phy == (mode == WILL_ESPNOW_PHY_FIXED_CONTROL ? WILL_NET_11G_6M :
                mode == WILL_ESPNOW_PHY_FIXED_DATA ? WILL_NET_11G_24M :
                lane == WILL_WCP_P0 ? WILL_NET_11G_6M : WILL_NET_11G_24M));
        }
    }
    will_net_phy_choice_t lease = will_net_phy_select(&resolved,WILL_WCP_P0,WILL_ESPNOW_PHY_BUSY_LEASE,WILL_NET_11G_24M,true);
    assert(lease.reused && lease.plane.phy == WILL_NET_11G_24M && lease.plane.window == 2);
    lease = will_net_phy_select(&resolved,WILL_WCP_P0,WILL_ESPNOW_PHY_BUSY_LEASE,WILL_NET_11G_6M,true);
    assert(!lease.reused && lease.plane.phy == WILL_NET_11G_6M && lease.plane.window == 2);
    lease = will_net_phy_select(&resolved,WILL_WCP_P2,WILL_ESPNOW_PHY_BUSY_LEASE,WILL_NET_11G_24M,true);
    assert(!lease.reused && lease.plane.phy == WILL_NET_11G_24M && lease.plane.window == 4);
    requested.data.phy=WILL_NET_11G_6M;
    assert(will_net_profile_resolve(&requested,&resolved));
    assert(will_net_initial_phy(&resolved,WILL_ESPNOW_PHY_PROFILE)==WILL_NET_11G_6M);
    assert(will_net_plane(&resolved,WILL_WCP_P2).phy==WILL_NET_11G_6M);
    assert(!will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,true,false));
    assert(will_net_credit_deployment(&resolved,WILL_ESPNOW_PHY_PROFILE,false,false,true));

    requested.control.phy = WILL_NET_11B_1M;
    requested.data.phy = WILL_NET_11G_54M;
    requested.data.window = 8;
    requested.rx_depth = 64;
    requested.timeout_ms = 10;
    assert(will_net_profile_resolve(&requested, &resolved));
    assert(will_net_plane(&resolved, WILL_WCP_P0).phy == WILL_NET_11B_1M);
    assert(will_net_plane(&resolved, WILL_WCP_P1).phy == WILL_NET_11G_54M);
    assert(will_net_plane(&resolved, WILL_WCP_P2).window == 8);
    assert(resolved.control.window == 2 && resolved.rx_depth == 64 &&
           resolved.timeout_ms == 10);
    requested.rx_depth = 65;
    assert(!will_net_profile_resolve(&requested, &resolved));
    requested.rx_depth = 2;
    requested.data.window = 9;
    assert(!will_net_profile_resolve(&requested, &resolved));
    requested.data.window = 1;
    requested.control.phy = WILL_NET_HT20_72M2 + 1;
    assert(!will_net_profile_resolve(&requested, &resolved));
    /* HT40 must be configured on both planes and keeps fixed-rate
     * credit events while preserving the existing window sizes. */
    requested.control.phy = WILL_NET_HT40_150M;
    requested.data.phy = WILL_NET_11G_54M;
    assert(!will_net_profile_resolve(&requested, &resolved));
    requested.control.phy = WILL_NET_11G_54M;
    requested.data.phy = WILL_NET_HT40_150M;
    assert(!will_net_profile_resolve(&requested, &resolved));
    requested.control.phy = WILL_NET_HT40_150M;
    assert(will_net_profile_resolve(&requested, &resolved));
    assert(resolved.control.phy == WILL_NET_HT40_150M &&
           resolved.data.phy == WILL_NET_HT40_150M);
    assert(resolved.control.window == 2 && resolved.data.window == 1);
    assert(will_net_initial_phy(&resolved, WILL_ESPNOW_PHY_PROFILE) == WILL_NET_HT40_150M);
    assert(will_net_credit_deployment(&resolved, WILL_ESPNOW_PHY_PROFILE, false, true, false));
    assert(!will_net_credit_deployment(&resolved, WILL_ESPNOW_PHY_PROFILE, false, false, false));
    assert(will_net_credit_deployment(&resolved, WILL_ESPNOW_PHY_PROFILE, false, false, true));
    assert(!will_net_credit_deployment(&resolved, WILL_ESPNOW_PHY_PROFILE, true, true, true));
    assert(!will_net_credit_deployment(&resolved, WILL_ESPNOW_PHY_BUSY_LEASE, false, true, true));
    requested.data.phy = WILL_NET_11G_54M;
    requested.control.phy = WILL_NET_11G_6M;
    requested.timeout_ms = 9;
    assert(!will_net_profile_resolve(&requested, &resolved));

    assert(will_kernel_wait_ticks(20, 19, 100) == 0);
    assert(will_kernel_wait_ticks(20, 20, 100) == 0);
    assert(will_kernel_wait_ticks(20, 21, 100) == 1);
    assert(will_kernel_wait_ticks(20, 30, 100) == 1);
    assert(will_kernel_wait_ticks(20, 31, 100) == 2);
    assert(will_kernel_wait_ticks(20, UINT64_MAX, 100) == UINT32_MAX);
    assert(will_kernel_wait_ticks(0, UINT64_MAX - 1, UINT32_MAX) == UINT32_MAX);
}
