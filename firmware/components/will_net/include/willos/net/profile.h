#ifndef WILLOS_NET_PROFILE_H
#define WILLOS_NET_PROFILE_H

#include "willos/net/wcp.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

typedef enum {
    WILL_NET_DEFAULT,
    WILL_NET_11B_1M,
    WILL_NET_11G_6M,
    WILL_NET_11G_24M,
    WILL_NET_11G_54M,
} will_net_phy_t;

typedef struct {
    will_net_phy_t phy;
    uint8_t window;
} will_net_plane_t;

typedef struct {
    will_net_plane_t control, data;
    uint8_t rx_depth;
    uint16_t timeout_ms;
} will_net_profile_t;

static inline will_net_plane_t will_net_plane(const will_net_profile_t *profile,
                                               will_wcp_priority_t priority) {
    return priority == WILL_WCP_P0 ? profile->control : profile->data;
}

/* A zero field inherits the build default. Host builds use Kconfig defaults. */
static inline bool will_net_profile_resolve(const will_net_profile_t *requested,
                                            will_net_profile_t *resolved) {
    if (!requested || !resolved)
        return false;
#ifdef ESP_PLATFORM
    const will_net_profile_t defaults = {
        .control = {CONFIG_WILL_NET_CONTROL_PHY, CONFIG_WILL_NET_CONTROL_WINDOW},
        .data = {CONFIG_WILL_NET_DATA_PHY, CONFIG_WILL_NET_DATA_WINDOW},
        .rx_depth = CONFIG_WILL_NET_RX_DEPTH,
        .timeout_ms = CONFIG_WILL_NET_CALLBACK_TIMEOUT_MS,
    };
#else
    const will_net_profile_t defaults = {
        .control = {WILL_NET_11G_6M, 2}, .data = {WILL_NET_11G_24M, 4},
        .rx_depth = 16, .timeout_ms = 1000,
    };
#endif
    will_net_profile_t profile = *requested;
    if (!profile.control.phy)
        profile.control.phy = defaults.control.phy;
    if (!profile.data.phy)
        profile.data.phy = defaults.data.phy;
    if (!profile.control.window)
        profile.control.window = defaults.control.window;
    if (!profile.data.window)
        profile.data.window = defaults.data.window;
    if (!profile.rx_depth)
        profile.rx_depth = defaults.rx_depth;
    if (!profile.timeout_ms)
        profile.timeout_ms = defaults.timeout_ms;
    if ((unsigned)profile.control.phy > WILL_NET_11G_54M ||
        (unsigned)profile.data.phy > WILL_NET_11G_54M ||
        profile.control.window > 8 || profile.data.window > 8 ||
        profile.rx_depth < 2 || profile.rx_depth > 64 ||
        profile.timeout_ms < 10 || profile.timeout_ms > 60000)
        return false;
    *resolved = profile;
    return true;
}

#endif
