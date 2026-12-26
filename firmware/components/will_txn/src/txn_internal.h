#pragma once
#include "willos/txn/transaction.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    will_txn_t *txn;
    uint32_t ticket;
    uint8_t peer;
} txn_link_t;
enum {
    TXN_LAYOUT_VERSION = 1,
    TXN_DIRECTORY_VERSION = 1,
    TXN_LAYOUT_BASE = 4,
    TXN_LAYOUT_PAGE_SIZE = 12
};
typedef struct {
    bool (*load)(const uint8_t *layout, uint8_t *data, size_t size);
    bool (*save)(const uint8_t *layout, const uint8_t *data, size_t size);
} txn_store_t;
struct will_txn {
    will_wcp_t *net;
    will_member_t *members;
    will_txn_config_t config;
    const txn_store_t *store;
    will_txn_participant_t participant;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    bool layout_bound, store_ready, store_attempted;
    bool staged;
    will_resource_t next;
    will_resource_t entries[WILL_TXN_RESOURCES];
    txn_link_t links[WILL_WCP_MAX_NODES + 1];
    will_txn_state_t state;
    uint64_t now, deadline, master_epoch;
    uint32_t sequence, version, generation;
    uint8_t local, resource, owner, votes;
    uint8_t requester;
    uint32_t request_id;
    uint64_t saves;
    bool failed;
};
bool txn_plan(will_txn_t *, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t);
bool txn_stage(will_txn_t *);
void txn_finish(will_txn_t *);
bool txn_prepare(will_txn_t *, const will_wcp_message_t *);
bool txn_vote(will_txn_t *, const will_wcp_message_t *);
void txn_decide(will_txn_t *, bool);
void txn_apply(will_txn_t *);
void txn_cancel_links(will_txn_t *);
will_txn_t *txn_create(will_wcp_t *, const will_txn_config_t *, const txn_store_t *);
bool txn_load(will_txn_t *, const uint8_t *layout);
bool txn_save(will_txn_t *);
size_t txn_snapshot(void *, uint8_t *, size_t);
bool txn_restore(void *, const uint8_t *, size_t);
