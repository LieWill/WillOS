#pragma once
#include "willos/txn/transaction.h"
#include <stdlib.h>
#include <string.h>

typedef struct txn_slot txn_slot_t;
typedef struct {
    txn_slot_t *slot;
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
    uint32_t sequence, version, request_id;
    uint8_t requester;
    will_txn_state_t state;
} txn_record_t;
struct txn_slot {
    will_txn_t *txn;
    will_resource_t next;
    txn_link_t links[WILL_WCP_MAX_NODES + 1];
    txn_record_t record;
    uint64_t deadline;
    uint8_t page, voters, votes;
    bool staged, failed;
};
struct will_txn {
    will_wcp_t *net;
    will_member_t *members;
    will_txn_config_t config;
    will_txn_store_ops_t store;
    will_txn_participant_t participant;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    bool layout_bound, store_ready, store_attempted, use_store, storage_failed;
    uint64_t store_sequence, commit_us;
    will_resource_t entries[WILL_TXN_RESOURCES];
    txn_record_t records[WILL_TXN_RESOURCES];
    txn_slot_t slots[WILL_TXN_MAX_IN_FLIGHT];
    will_txn_state_t state;
    uint64_t now, master_epoch, saves;
    uint32_t sequence, snapshot_sequence;
    uint8_t local;
};
uint8_t txn_voters(const will_txn_t *);
bool txn_plan(will_txn_t *, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t,
              will_resource_t *);
txn_slot_t *txn_by_sequence(will_txn_t *, uint32_t);
const txn_slot_t *txn_by_page(const will_txn_t *, uint8_t);
txn_slot_t *txn_slot(will_txn_t *, uint8_t);
bool txn_stage(txn_slot_t *);
void txn_finish(txn_slot_t *);
bool txn_prepare(will_txn_t *, const will_wcp_message_t *);
bool txn_vote(will_txn_t *, const will_wcp_message_t *);
void txn_decide(txn_slot_t *, bool);
void txn_apply(txn_slot_t *);
void txn_cancel_links(txn_slot_t *);
will_txn_t *txn_create(will_wcp_t *, const will_txn_config_t *, const will_txn_store_ops_t *);
bool txn_load(will_txn_t *, const uint8_t *layout);
bool txn_save(will_txn_t *, uint8_t page, will_resource_t previous);
void txn_recover_slots(will_txn_t *, uint64_t epoch, uint32_t sequence);
size_t txn_snapshot(void *, uint8_t *, size_t);
bool txn_restore(void *, const uint8_t *, size_t);
