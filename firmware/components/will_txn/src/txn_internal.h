#pragma once
#include "willos/txn/transaction.h"
#include <stdlib.h>
#include <string.h>

typedef struct txn_slot txn_slot_t;
enum { TXN_BATCH_CONTEXTS = 8, TXN_DIRECT = 0x80 };
typedef struct {
    will_txn_t *txn;
    uint32_t ticket, version;
    uint32_t sequences[WILL_TXN_MAX_IN_FLIGHT];
    uint8_t count, peer;
    bool decision;
} txn_batch_link_t;
typedef struct {
    txn_slot_t *slot;
    uint32_t ticket;
    uint8_t peer;
} txn_link_t;
enum {
    TXN_LAYOUT_VERSION = WILL_TXN_RESOURCES == 256 ? 2 : 1,
    TXN_DIRECTORY_VERSION = 1,
    TXN_LAYOUT_BASE = 4,
    TXN_LAYOUT_PAGE_SIZE = 12
};
/* Local replay record only; snapshots and wire messages encode fields
 * independently. Keep the complete sequence/version/request identity, and
 * store the four in-memory states in one byte rather than an enum word. */
_Static_assert(WILL_TXN_IDLE == 0 && WILL_TXN_PREPARING == 1 &&
               WILL_TXN_COMMITTED == 2 && WILL_TXN_ABORTED == 3,
               "Unexpected transaction replay state values");
typedef struct {
    uint32_t sequence, version, request_id;
    uint8_t requester, state;
} txn_record_t;
struct txn_slot {
    will_txn_t *txn;
    will_resource_t next;
    txn_link_t links[WILL_WCP_MAX_NODES + 1];
    txn_record_t record;
    uint64_t deadline;
    uint64_t notify_deadline;
    uint8_t page, peer_cursor;
    will_node_mask_t voters, votes, prepare_pending, notify_pending, batch_decisions;
    bool vote_pending;
    uint8_t prepare_body[27];
    bool staged, failed, direct, combined;
};
struct will_txn {
    will_wcp_t *net;
    will_member_t *members;
    will_txn_config_t config;
    will_txn_store_ops_t store;
    will_txn_participant_t participant;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    bool direct_capable;
    bool layout_bound, store_ready, store_attempted, use_store, storage_failed;
    uint64_t store_sequence, commit_us;
    bool digest_valid;
    uint64_t directory_revision, directory_digest;
    will_resource_t entries[WILL_TXN_RESOURCES];
    txn_record_t records[WILL_TXN_RESOURCES];
    txn_slot_t slots[WILL_TXN_MAX_IN_FLIGHT];
    txn_batch_link_t batch_links[TXN_BATCH_CONTEXTS];
    will_txn_state_t state;
    uint64_t now, master_epoch, saves;
    uint32_t sequence, snapshot_sequence;
    uint8_t local, fanout_cursor;
    uint64_t fanout_retry;
    uint32_t fanout_progress;
};
will_node_mask_t txn_voters(const will_txn_t *);
bool txn_plan(will_txn_t *, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t,
              will_resource_t *);
txn_slot_t *txn_by_sequence(will_txn_t *, uint32_t);
const txn_slot_t *txn_by_page(const will_txn_t *, uint8_t);
txn_slot_t *txn_slot(will_txn_t *, uint8_t);
bool txn_stage(txn_slot_t *);
void txn_finish(txn_slot_t *);
bool txn_prepare(will_txn_t *, const will_wcp_message_t *);
bool txn_prepare_deferred(will_txn_t *, const will_wcp_message_t *);
bool txn_vote(will_txn_t *, const will_wcp_message_t *);
void txn_decide(txn_slot_t *, bool);
void txn_decide_batch(txn_slot_t **, unsigned);
void txn_publish_decision(txn_slot_t *);
will_wcp_status_t txn_send_prepare(txn_slot_t *, uint8_t);
will_wcp_status_t txn_send_notification(txn_slot_t *, uint8_t);
will_wcp_status_t txn_send_vote(txn_slot_t *);
void txn_apply(txn_slot_t *);
void txn_cancel_links(txn_slot_t *);
will_txn_t *txn_create(will_wcp_t *, const will_txn_config_t *, const will_txn_store_ops_t *);
bool txn_load(will_txn_t *, const uint8_t *layout);
bool txn_save(will_txn_t *, uint8_t page, will_resource_t previous);
bool txn_save_batch(will_txn_t *, const uint8_t *pages,
                    const will_resource_t *previous, unsigned count);
void txn_recover_slots(will_txn_t *, uint64_t epoch, uint32_t sequence);
size_t txn_snapshot(void *, uint8_t *, size_t);
bool txn_restore(void *, const uint8_t *, size_t);
