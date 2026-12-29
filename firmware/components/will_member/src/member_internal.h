#pragma once
#include "willos/member/membership.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t version, serial;
    uint16_t size;
    uint8_t body[WILL_NODE_MASK_BYTES + 8 * WILL_WCP_MAX_NODES + 224];
} member_base_t;
typedef struct {
    member_base_t base;
    bool diff;
    will_member_t *owner;
    uint32_t ticket, version;
    uint64_t retry, admission_retry;
    uint32_t snapshot_token, confirmed_token, confirmed_version;
    uint32_t admission_ticket, admission_sent, admission_acked;
    will_node_mask_t bit;
} member_link_t;
struct will_member {
    will_wcp_t *net;
    uint8_t local;
    will_member_view_t view, reported;
    will_member_hooks_t hooks;
    member_link_t links[WILL_WCP_MAX_NODES + 1];
    uint64_t now, next_request;
    uint32_t snapshot_serial, admission_serial, received_serial;
    will_node_mask_t announced, admitted;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    bool layout_bound;
    will_member_stats_t stats;
};
will_node_mask_t member_confirmed(const will_member_t *);
bool member_receive(will_wcp_t *, const will_wcp_message_t *, void *);
void member_heartbeat(will_member_t *);
void member_recover(will_member_t *);
void member_join(will_member_t *, uint8_t, uint64_t);
