#include "willos/net/wcp_espnow.h"
#if __has_include("wcp_local_profile.h")
#include "wcp_local_profile.h"
#endif

bool will_wcp_load_profile(will_wcp_config_t *config,
                           will_wcp_espnow_config_t *radio) {
#if __has_include("wcp_local_profile.h")
    *config = local_wcp;
    *radio = local_radio;
    return true;
#else
    (void)config;
    (void)radio;
    return false;
#endif
}
