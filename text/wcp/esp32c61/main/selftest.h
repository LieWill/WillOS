#ifndef WILL_WCP_SELFTEST_H
#define WILL_WCP_SELFTEST_H
#include "willos/net/wcp.h"

typedef struct {
    will_wcp_transport_t radio;
    will_wcp_config_t config;
    will_wcp_t *wcp;
    uint64_t deadline, bulk_at, probe_at, bulk_epoch;
    uint64_t seen_epoch[WILL_WCP_MAX_NODES + 1], epochs[WILL_WCP_MAX_NODES + 1];
    uint32_t wanted, online, received, dropped;
    uint8_t target, bulk_target, bulk_source;
    unsigned phase;
    bool started, submitted, confirmed, replied, bulk_received, done, passed;
    uint8_t payload[WILL_WCP_MAX_MESSAGE];
} will_wcp_selftest_t;

bool will_wcp_selftest_configure(will_wcp_selftest_t *, will_wcp_config_t *);
bool will_wcp_selftest_attach(will_wcp_selftest_t *, will_wcp_t *);
void will_wcp_selftest_tick(will_wcp_t *, uint64_t now_ms, void *);
void will_wcp_selftest_fault(will_wcp_selftest_t *, const char *reason);
#endif
