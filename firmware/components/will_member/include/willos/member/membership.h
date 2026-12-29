#pragma once
enum { WILL_MEMBER_SNAPSHOT_MAX = 3372, WILL_MEMBER_LAYOUT_BYTES = 16 };
#include "willos/net/wcp.h"

typedef struct will_member will_member_t;
typedef struct { uint32_t term; uint8_t leader_id; } will_leader_t;
typedef enum { WILL_MEMBER_ALL, WILL_MEMBER_QUORUM } will_member_policy_t;
typedef struct { uint32_t full, diff, fallback; uint64_t bytes; } will_member_stats_t;
bool will_member_set_leader(will_member_t *, will_leader_t);
bool will_member_set_policy(will_member_t *, will_member_policy_t);
will_node_mask_t will_member_participants(const will_member_t *);
uint64_t will_member_deadline(const will_member_t *);
void will_member_stats(const will_member_t *, will_member_stats_t *);
typedef struct {
    uint64_t epoch[WILL_WCP_MAX_NODES + 1];
    uint32_t version;
    uint8_t master;
    will_node_mask_t roster, reachable, synchronized;
    will_member_policy_t policy;
    will_leader_t leader;
} will_member_view_t;
typedef struct {
    size_t (*snapshot)(void *, uint8_t *, size_t);
    bool (*restore)(void *, const uint8_t *, size_t);
    void (*changed)(void *, const will_member_view_t *);
    void *ctx;
} will_member_hooks_t;
will_member_t *will_member_create(will_wcp_t *, uint8_t master, will_node_mask_t roster,
                                  will_member_hooks_t hooks);
void will_member_destroy(will_member_t *);
void will_member_poll(will_member_t *, uint64_t now_ms);
const will_member_view_t *will_member_view(const will_member_t *);
bool will_member_ready(const will_member_t *);
bool will_member_matches(const will_member_t *, uint8_t peer, uint32_t version);
will_node_mask_t will_member_bit(uint8_t id);
bool will_member_configure_mesh(will_wcp_config_t *, uint8_t master,
                                will_node_mask_t roster);
void will_member_resync(will_member_t *, uint8_t peer);
/* Bind the versioned VIEW prefix before installing a view. Byte zero is
 * reserved as the prefix marker and must be zero. */
bool will_member_bind_layout(will_member_t *,
                             const uint8_t layout[WILL_MEMBER_LAYOUT_BYTES]);
