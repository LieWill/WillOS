#ifndef WILL_WCP_BENCH_H
#define WILL_WCP_BENCH_H
#include "willos/net/wcp_espnow.h"
typedef enum {
    BENCH_WCP,
    BENCH_TCP,
    BENCH_UDP,
    BENCH_SELFTEST,
    BENCH_CLUSTER,
    BENCH_RUNTIME
} bench_mode_t;
typedef struct {
    will_wcp_config_t wcp;
    will_wcp_espnow_config_t radio;
    bench_mode_t mode;
    size_t payload;
    unsigned interval_ms, seconds;
    const char *ssid, *password;
    bool all_send, same_priority, link_only;
    uint8_t master;
    will_node_mask_t roster;
} bench_profile_t;
bool bench_profile(bench_profile_t *);
void bench_ip(const bench_profile_t *);
uint64_t bench_compute_us(void);
#endif
