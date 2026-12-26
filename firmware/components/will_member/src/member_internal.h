#pragma once
#include "willos/member/membership.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    will_member_t *owner;
    uint32_t ticket, version;
    uint64_t retry;
    uint8_t bit;
} member_link_t;
struct will_member {
    will_wcp_t *net;
    uint8_t local;
    will_member_view_t view, reported;
    will_member_hooks_t hooks;
    member_link_t links[WILL_WCP_MAX_NODES + 1];
    uint64_t now, next_request;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    bool layout_bound;
};
bool member_receive(will_wcp_t *, const will_wcp_message_t *, void *);
void member_heartbeat(will_member_t *);
void member_recover(will_member_t *);
void member_join(will_member_t *, uint8_t, uint64_t);
