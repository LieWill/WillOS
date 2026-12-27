#include "willos/kernel/deadline.h"
#include "willos/net/profile.h"

static void test_profile(void) {
    will_net_profile_t requested = {0}, resolved;
    assert(will_net_profile_resolve(&requested, &resolved));
    assert(resolved.control.phy == WILL_NET_11G_6M && resolved.control.window == 2);
    assert(resolved.data.phy == WILL_NET_11G_24M && resolved.data.window == 4);
    assert(resolved.rx_depth == 16 && resolved.timeout_ms == 1000);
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
    requested.control.phy = WILL_NET_11G_54M + 1;
    assert(!will_net_profile_resolve(&requested, &resolved));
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
