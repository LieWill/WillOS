#pragma once
#include "willos/member/membership.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#ifdef CONFIG_WILL_PMA_WINDOW
enum { WILL_TXN_RESOURCES = 4 };
#else
enum { WILL_TXN_RESOURCES = 16 };
#endif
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
    will_wcp_status_t (*progress)(void *);
    void (*finish)(void *, will_resource_t committed);
} will_txn_participant_t;
bool will_txn_participant(will_txn_t *, const will_txn_participant_t *);
will_wcp_status_t will_txn_change(will_txn_t *, uint8_t page, uint8_t owner,
                                  uint32_t generation, uint32_t ownership,
                                  uint32_t bytes, uint32_t timeout_ms);

typedef enum {
    WILL_TXN_IDLE,
    WILL_TXN_PREPARING,
    WILL_TXN_COMMITTED,
    WILL_TXN_ABORTED
} will_txn_state_t;
typedef struct {
    uint8_t master, roster;
    bool (*load)(void *, uint8_t *, size_t);
    bool (*save)(void *, const uint8_t *, size_t);
    void (*changed)(void *, const will_member_view_t *);
    void *ctx;
} will_txn_config_t;
will_txn_t *will_txn_create(will_wcp_t *, const will_txn_config_t *);
/* Attach the address layout before the first view is installed. A bound
 * transaction service can only be attached again with the same layout. */
bool will_txn_bind_layout(will_txn_t *, will_wcp_t *, uint64_t base,
                          uint32_t page_size);
void will_txn_destroy(will_txn_t *);
void will_txn_poll(will_txn_t *, uint64_t now_ms);
bool will_txn_ready(const will_txn_t *);
const will_member_view_t *will_txn_view(const will_txn_t *);
will_wcp_status_t will_txn_begin(will_txn_t *, uint8_t resource, uint8_t owner,
                                 uint32_t expected_generation,
                                 uint32_t timeout_ms);
will_wcp_status_t will_txn_request(will_txn_t *, uint8_t page, uint8_t owner,
    uint32_t generation, uint32_t ownership, uint32_t bytes, uint32_t timeout_ms,
    uint8_t requester, uint32_t request_id);
bool will_txn_committed(const will_txn_t *, uint8_t requester, uint32_t id,
                        uint8_t page, uint32_t view);
uint64_t will_txn_deadline(const will_txn_t *);
uint64_t will_txn_saves(const will_txn_t *);
bool will_txn_abort(will_txn_t *);
will_txn_state_t will_txn_state(const will_txn_t *);
bool will_txn_get(const will_txn_t *, uint8_t resource, will_resource_t *out);
/* View readiness is independent of a transaction being in flight.
 * A pending resource retains its committed value until the decision. */
bool will_txn_view_ready(const will_txn_t *);
bool will_txn_pending(const will_txn_t *, uint8_t resource,
                      will_resource_t *current, uint8_t *next_owner);
