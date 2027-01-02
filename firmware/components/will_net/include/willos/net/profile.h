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
    WILL_NET_HT40_150M,
    /* Append: preserve the numeric values of existing profiles. */
    WILL_NET_HT20_72M2,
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

/* Local PHY policy changes no WCP wire contract or submission windows. */
typedef enum {
    WILL_ESPNOW_PHY_PROFILE = 0,
    WILL_ESPNOW_PHY_FIXED_CONTROL,
    WILL_ESPNOW_PHY_FIXED_DATA,
    WILL_ESPNOW_PHY_BUSY_LEASE
} will_wcp_espnow_phy_policy_t;

typedef struct {
    will_net_plane_t plane;
    bool reused;
} will_net_phy_choice_t;

/* Pure owner selection: `fresh_positive_feedback` must be true only for
 * authenticated protocol ACK or nonzero WINDOW on the same peer, within a
 * bounded data-rate lease. No data-plane window increase for P0. */
static inline will_net_phy_choice_t will_net_phy_select(
        const will_net_profile_t *profile, will_wcp_priority_t priority,
        will_wcp_espnow_phy_policy_t policy, will_net_phy_t applied,
        bool fresh_positive_feedback) {
    will_net_phy_choice_t c = {.plane = will_net_plane(profile, priority)};
    if (policy == WILL_ESPNOW_PHY_FIXED_CONTROL) c.plane.phy = profile->control.phy;
    else if (policy == WILL_ESPNOW_PHY_FIXED_DATA) c.plane.phy = profile->data.phy;
    else if (policy == WILL_ESPNOW_PHY_BUSY_LEASE && priority == WILL_WCP_P0 &&
             fresh_positive_feedback && applied == profile->data.phy &&
             profile->data.phy != profile->control.phy) {
        c.plane.phy = applied;
        c.reused = true;
    }
    return c;
}

/* Initial peer add/mod uses the effective P0 rate, not an unselected
 * legacy control rate, so fixed-data mode does not require an initial
 * switch on its first JOIN or reconnect. */
static inline will_net_phy_t will_net_initial_phy(const will_net_profile_t *profile,
    will_wcp_espnow_phy_policy_t policy) {
    return will_net_phy_select(profile, WILL_WCP_P0, policy, WILL_NET_DEFAULT, false).plane.phy;
}

/* True for an effective, explicitly known fixed PHY. Split/lease/custom
 * modes retain the earlier bounded polling path. */
static inline bool will_net_credit_compatible(const will_net_profile_t *profile,
        will_wcp_espnow_phy_policy_t policy, bool custom_rate) {
    if (!profile || custom_rate || (unsigned)policy > WILL_ESPNOW_PHY_FIXED_DATA)
        return false;
    return policy == WILL_ESPNOW_PHY_FIXED_CONTROL ||
           policy == WILL_ESPNOW_PHY_FIXED_DATA ||
           profile->control.phy == profile->data.phy;
}

/* The tested fixed-rate production defaults use real credit events. Explicit
 * lower fixed profiles retain legacy waiting unless the app opts in. An
 * explicit split/custom/lease policy never silently changes waiting behavior. */
static inline bool will_net_credit_deployment(const will_net_profile_t *profile,
        will_wcp_espnow_phy_policy_t policy, bool custom_rate,
        bool default_enabled, bool explicit_request) {
    return will_net_credit_compatible(profile, policy, custom_rate) &&
        (explicit_request || (default_enabled &&
            (will_net_initial_phy(profile, policy) == WILL_NET_11G_24M ||
             will_net_initial_phy(profile, policy) == WILL_NET_HT40_150M ||
             will_net_initial_phy(profile, policy) == WILL_NET_HT20_72M2)));
}

/* Global SDK credit, not a peer RF transmission quota. A ready P0 may use
 * its unchanged control window; a data admission may only use the lesser
 * original data window or control window minus one. */
static inline unsigned will_net_credit_limit(const will_net_profile_t *profile,
        uint8_t lane,bool headroom) {
    unsigned control=profile->control.window,data=profile->data.window;
    if(headroom && control>1 && data>=control) data=control-1;
    return lane==UINT8_MAX?(control>data?control:data):lane?data:control;
}

/* Compatibility shim for previous callers. The resolver now has the same
 * fixed HT20 default regardless of peer count or primary channel. */
static inline void will_net_pair_defaults(will_net_profile_t *profile, unsigned peers,
                                           unsigned channel, bool custom) {
    (void)profile; (void)peers; (void)channel; (void)custom;
}

/* A zero rate inherits the build default (fixed HT20 MCS7 SGI, 72.2 Mbps
 * on both planes unless the explicit Kconfig profile is enabled). Explicit nonzero
 * app fields are still honored, including lower-rate compatibility. */
static inline bool will_net_profile_resolve(const will_net_profile_t *requested,
                                            will_net_profile_t *resolved) {
    if (!requested || !resolved)
        return false;
#ifdef ESP_PLATFORM
    const will_net_profile_t defaults = {
#if defined(CONFIG_WILL_NET_EXPLICIT_PHY_PROFILE) && CONFIG_WILL_NET_EXPLICIT_PHY_PROFILE
        .control = {CONFIG_WILL_NET_CONTROL_PHY, CONFIG_WILL_NET_CONTROL_WINDOW},
        .data = {CONFIG_WILL_NET_DATA_PHY, CONFIG_WILL_NET_DATA_WINDOW},
#else
        /* Ignore stale generated PHY defaults unless explicitly overridden. */
        .control = {WILL_NET_HT20_72M2, CONFIG_WILL_NET_CONTROL_WINDOW},
        .data = {WILL_NET_HT20_72M2, CONFIG_WILL_NET_DATA_WINDOW},
#endif
        .rx_depth = CONFIG_WILL_NET_RX_DEPTH,
        .timeout_ms = CONFIG_WILL_NET_CALLBACK_TIMEOUT_MS,
    };
#else
    const will_net_profile_t defaults = {
        .control = {WILL_NET_HT20_72M2, 2}, .data = {WILL_NET_HT20_72M2, 4},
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
    if ((unsigned)profile.control.phy > WILL_NET_HT20_72M2 ||
        (unsigned)profile.data.phy > WILL_NET_HT20_72M2 ||
        ((profile.control.phy == WILL_NET_HT40_150M) !=
         (profile.data.phy == WILL_NET_HT40_150M)) ||
        profile.control.window > 8 || profile.data.window > 8 ||
        profile.rx_depth < 2 || profile.rx_depth > 64 ||
        profile.timeout_ms < 10 || profile.timeout_ms > 60000)
        return false;
    *resolved = profile;
    return true;
}

#endif
