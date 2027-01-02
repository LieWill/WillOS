/* Private single-owner state for negotiated, crash-stop P2P custody. */
#pragma once
enum { PEER_LEGACY_SLOTS = 3, PEER_SLOTS = 4, PEER_RECEIPTS = 6, PEER_H = 32,
       PEER_PROBE_MS = 250, PEER_TTL_MS = 900, PEER_RETRY_MS = 100, PEER_IDLE_MS = 2000, PEER_JITTER_MS = 200,
       PEER_SUSPECT_MS = 3000, PEER_OFFLINE_MS = 6000 };
#include "peer_serial.h"
enum { P_FREE=0, P_UNKNOWN=254, P_CONFLICT=255 };
typedef struct { uint8_t owner[256]; uint16_t serial[256]; } peer_view_t;
_Static_assert(sizeof(peer_view_t)==768,"peer page routing view");
typedef struct { uint32_t gen, serial; uint16_t bytes; uint8_t node; } peer_hint_t;
typedef struct {
    uint64_t source_epoch, target_epoch;
    uint32_t gen, serial, id; /* serial before transfer; id chosen by target */
    uint16_t bytes;
    uint8_t page, source, target;
} peer_key_t;
typedef struct {
    peer_key_t key;
    uint8_t *stage;
    uint64_t deadline, retry, seek_due;
    uint32_t ticket;
    uint8_t probe_cursor, redirects;
    will_gaddr_done_t done;
    void *ctx;
    bool sent, receipt_blocked;
} peer_wait_t;
typedef struct {
    peer_key_t key;
    uint32_t crc, ticket;
    uint64_t retry;
    uint8_t attempts; /* 0 until first successful WCP submission; then capped backoff */
    bool crc_ready, delivered, query_issued, reacquire_seen;
} peer_send_t;
typedef struct {
    peer_key_t key;
    uint64_t retry;
    will_wdsm_memory_t *memory; /* stable while the ACK ticket is live */
    uint32_t ticket;
    bool announced, drain_attempted, drain_ticket;
} peer_ack_t;
typedef struct {
    peer_key_t key;
    uint64_t retry, deadline;
    will_gaddr_done_t done;
    void *ctx;
} peer_retire_t;
typedef struct {
    uint32_t id, gen, asked_at, proved;
    will_node_mask_t asked;
    uint8_t holder, page;
} peer_evidence_t;
typedef struct peer_pages {
    uint32_t locks[(WILL_TXN_RESOURCES+31)/32];
    peer_retire_t retires[PEER_LEGACY_SLOTS];
    peer_view_t view;
    uint32_t generation[256];
    uint16_t lap[256]; /* separate anti-ABA witness */
    /* Remember the most recent actual search per page. A delayed older
     * statement cannot undo custody. Conflicting equal revisions quarantine. */
    peer_evidence_t evidence[PEER_RECEIPTS]; /* bounded; never evict an active lookup */
    unsigned ev_cursor;
    /* Separate advisory ledger; p_key/nonce on the radio is not a portable
     * signature. Only an original endpoint reports to the current leader. */
    peer_key_t observations[WILL_TXN_RESOURCES];
    uint32_t direct[(WILL_TXN_RESOURCES+31)/32], outgoing[(WILL_TXN_RESOURCES+31)/32];
    uint64_t hint_digest, hint_deadline, hint_anchor_rev, hint_leader_digest;
    uint32_t hint_revision, hint_ticket, hint_flood_round;
    uint8_t hint_bucket, hint_offer_cursor;
    bool hints_needed;
    peer_key_t hint_offer;
    uint32_t quarantine[(WILL_TXN_RESOURCES+31)/32];
    peer_wait_t waits[PEER_SLOTS];
    peer_send_t sends[PEER_SLOTS];
    peer_ack_t acks[PEER_RECEIPTS];
    uint64_t until, probe_due, leader_epoch;
    uint64_t keep_due, next_probe[WILL_WCP_MAX_NODES+1];
    uint32_t keep_ticket;
    will_node_mask_t probed;
    bool hint_mismatch;
    bool pipeline, pipeline_waiting_credit, fault_fifo, receipt_wake, receipt_drain, receipt_proof;
    uint8_t pipeline_cursor;
    uint32_t nonce, term, lease_sequence, observed_sequence;
    uint64_t mismatch_rev, mismatch_digest, repair_after;
    bool mismatch_seen;
    uint8_t leader;
    will_wdsm_peer_stats_t stats;
} peer_pages_t;

static inline peer_hint_t p_route(const peer_pages_t *p,unsigned pg) {
    uint8_t owner=p->view.owner[pg];
    return (peer_hint_t){p->generation[pg], ((uint32_t)p->lap[pg]<<16)|p->view.serial[pg],
        owner==P_FREE?0:4096,owner};
}
static inline void p_record(peer_pages_t *p,unsigned pg,uint32_t gen,uint8_t owner,uint32_t serial) {
    if (p->generation[pg]!=gen) p->quarantine[pg/32]&=~(UINT32_C(1)<<(pg%32));
    p->generation[pg]=gen;
    p->view.owner[pg]=owner;
    p->view.serial[pg]=(uint16_t)serial;
    p->lap[pg]=(uint16_t)(serial>>16);
}
