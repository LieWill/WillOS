#pragma once
#include "willos/member/membership.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_WILL_PMA_WINDOW) && !defined(CONFIG_WILL_PMA_BUDDY)
#define WILL_TXN_RESOURCES 4
#elif defined(CONFIG_WILL_PSRAM_WINDOW) || defined(CONFIG_WILL_PMA_BUDDY)
#define WILL_TXN_RESOURCES 16
#else
#define WILL_TXN_RESOURCES 256
#endif
/* A one-byte wire index represents every page, including 255. Counts are
 * wider, and callers validate before converting to an on-wire index. */
static inline bool will_txn_page_valid(uint32_t page) {
    return page < WILL_TXN_RESOURCES;
}
enum { WILL_TXN_MAX_IN_FLIGHT = 3 };
enum { WILL_TXN_STORE_SIZE = 13 * WILL_TXN_RESOURCES };
typedef struct will_txn will_txn_t;
typedef struct {
    uint8_t owner;
    uint32_t generation, ownership, bytes;
} will_resource_t;
/* One participant per transaction service. prepare reserves storage and
 * freezes the old owner. progress runs on the leader after unanimous votes.
 * finish reconciles local buffers with the durable decision or snapshot. */
typedef struct {
    void *ctx;
    bool (*prepare)(void *, uint32_t sequence, uint8_t page,
                    will_resource_t previous, will_resource_t next);
    will_wcp_status_t (*progress)(void *, uint32_t sequence, uint8_t page);
    void (*finish)(void *, uint32_t sequence, uint8_t page, will_resource_t committed);
} will_txn_participant_t;
bool will_txn_participant(will_txn_t *, const will_txn_participant_t *);
/* Opt in only for WDSM participants that implement the direct transfer
 * protocol. The source PREPARE also carries a copy grant. */
bool will_txn_direct_participant(will_txn_t *, const will_txn_participant_t *);
bool will_txn_direct_move(const will_txn_t *, uint32_t sequence, will_page_id_t page);
will_wcp_status_t will_txn_change(will_txn_t *, will_page_id_t page, uint8_t owner,
                                  uint32_t generation, uint32_t ownership,
                                  uint32_t bytes, uint32_t timeout_ms);

typedef enum {
    WILL_TXN_IDLE,
    WILL_TXN_PREPARING,
    WILL_TXN_COMMITTED,
    WILL_TXN_ABORTED
} will_txn_state_t;
typedef struct {
    uint8_t master;
    will_node_mask_t roster;
    bool (*load)(void *, uint8_t *, size_t);
    bool (*save)(void *, const uint8_t *, size_t);
    void (*changed)(void *, const will_member_view_t *);
    void *ctx;
} will_txn_config_t;
will_txn_t *will_txn_create(will_wcp_t *, const will_txn_config_t *);

typedef enum {
    WILL_TXN_STORE_OK,
    WILL_TXN_STORE_MISSING,
    WILL_TXN_STORE_ERROR
} will_txn_store_result_t;
/* One service serializes this backend. read takes the capacity and returns
 * the actual size on success. An interrupted write may leave the old or new
 * record. commit makes the preceding write durable. close and now_us are
 * optional. A successful create owns ctx until destroy. */
typedef struct {
    void *ctx;
    will_txn_store_result_t (*read)(void *, const char *, uint8_t *, size_t *);
    bool (*write)(void *, const char *, const uint8_t *, size_t);
    bool (*commit)(void *);
    void (*close)(void *);
    uint64_t (*now_us)(void *);
} will_txn_store_ops_t;
will_txn_t *will_txn_create_with_store(will_wcp_t *, const will_txn_config_t *,
                                       const will_txn_store_ops_t *);
/* A failure may leave a decision indeterminate. Service stays fenced until
 * the caller recreates it and replays durable storage. */
bool will_txn_storage_failed(const will_txn_t *);
uint64_t will_txn_commit_us(const will_txn_t *);
/* Reconfigure a quiescent service. A promoted replica must have an
 * installed directory. Durable followers need external reconciliation. */
bool will_txn_set_leader(will_txn_t *, will_leader_t);
bool will_txn_set_policy(will_txn_t *, will_member_policy_t);

/* Attach the address layout before the first view is installed. A bound
 * transaction service can only be attached again with the same layout. */
/* One-way startup selection. Different custody modes have incompatible VIEW
 * and persistent allocation layouts. Never toggle on a live directory. */
bool will_txn_enable_peer_pages(will_txn_t *);
/* Same P2P wire transfers, distinct persistent/member layout identity.
 * Must be selected before any directory bind or VIEW. */
bool will_txn_enable_transparent_peer_pages(will_txn_t *);
bool will_txn_transparent_peer_pages(const will_txn_t *);
/* Canonical committed allocation anchors, NOT physical token/owner hints.
 * revision=sum(page generations), digest is diagnostic, not authentication. */
bool will_txn_directory_digest(will_txn_t *,uint64_t *revision,uint64_t *digest);
bool will_txn_request_directory_sync(will_txn_t *);
bool will_txn_peer_pages(const will_txn_t *);
bool will_txn_bind_layout(will_txn_t *, will_wcp_t *, uint64_t base,
                          uint32_t page_size);
void will_txn_destroy(will_txn_t *);
void will_txn_poll(will_txn_t *, uint64_t now_ms);
bool will_txn_ready(const will_txn_t *);
const will_member_view_t *will_txn_view(const will_txn_t *);
will_wcp_status_t will_txn_begin(will_txn_t *, will_page_id_t resource, uint8_t owner,
                                 uint32_t expected_generation,
                                 uint32_t timeout_ms);
will_wcp_status_t will_txn_request(will_txn_t *, will_page_id_t page, uint8_t owner,
    uint32_t generation, uint32_t ownership, uint32_t bytes, uint32_t timeout_ms,
    uint8_t requester, uint32_t request_id);
enum { WILL_TXN_PREPARE_BYTES = 27 };
will_wcp_status_t will_txn_staged_request(will_txn_t *, will_page_id_t, uint8_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t);
bool will_txn_combined(will_txn_t *, uint32_t sequence, uint8_t *body);
bool will_txn_receive_prepare(will_txn_t *, const will_wcp_message_t *);
bool will_txn_committed(const will_txn_t *, uint8_t requester, uint32_t id,
                        will_page_id_t page, uint32_t view);
uint64_t will_txn_deadline(const will_txn_t *);
uint64_t will_txn_page_deadline(const will_txn_t *, will_page_id_t page);
bool will_txn_has_pending(const will_txn_t *);
will_node_mask_t will_txn_participants(const will_txn_t *);
void will_txn_sync_stats(const will_txn_t *, will_member_stats_t *);
uint64_t will_txn_service_deadline_ms(const will_txn_t *);
uint64_t will_txn_saves(const will_txn_t *);
bool will_txn_abort(will_txn_t *);
will_txn_state_t will_txn_state(const will_txn_t *);
will_txn_state_t will_txn_page_state(const will_txn_t *, will_page_id_t page);
bool will_txn_page_ready(const will_txn_t *, will_page_id_t page);
bool will_txn_get(const will_txn_t *, will_page_id_t resource, will_resource_t *out);
/* View readiness is independent of a transaction being in flight.
 * A pending resource retains its committed value until the decision. */
bool will_txn_view_ready(const will_txn_t *);
bool will_txn_pending(const will_txn_t *, will_page_id_t resource,
                      will_resource_t *current, uint8_t *next_owner);

uint8_t will_txn_preparing_requester(const will_txn_t *, uint32_t sequence, will_page_id_t page);
