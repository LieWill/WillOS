#ifndef WILLOS_GADDR_H
#define WILLOS_GADDR_H

#include "willos/common/status.h"
#include "willos/txn/transaction.h"

typedef struct will_gaddr_space will_gaddr_space_t;

typedef enum {
    WILL_PAGE_FREE,
    WILL_PAGE_RESERVED,
    WILL_PAGE_ALLOCATED,
    WILL_PAGE_RELEASING,
    WILL_PAGE_MIGRATING,
    WILL_PAGE_OWNED = WILL_PAGE_ALLOCATED,
    WILL_PAGE_RECLAIMING = WILL_PAGE_RELEASING,
} will_page_state_t;

typedef struct {
    will_node_id_t owner;
    will_epoch_t master_epoch;
    will_version_t view, generation, ownership;
    uint32_t bytes;
    will_page_state_t state;
    will_leader_t leader;
} will_page_entry_t;

/* All nodes must use the same base and page size. A space has exactly
 * WILL_TXN_RESOURCES pages. A space borrows the network and transaction
 * service. Create one per WCP session and destroy it before those services.
 * Create before polling. The master may load its NVS directory here.
 * Subsequent calls and callbacks run on the WCP owner task. */
will_gaddr_space_t *will_gaddr_create(will_wcp_t *net, will_txn_t *txn,
                                      will_gaddr_t base, uint32_t page_size);
void will_gaddr_destroy(will_gaddr_space_t *space);
void will_gaddr_poll(will_gaddr_space_t *space, uint64_t now_ms);

bool will_gaddr_page_base(const will_gaddr_space_t *space, will_page_id_t page,
                          will_gaddr_t *out);
bool will_gaddr_locate(const will_gaddr_space_t *space, will_gaddr_t address,
                       will_page_id_t *page, uint32_t *offset);
/* A synchronized view is required for both queries. A reserved/releasing
 * page preserves its last committed owner and generation during prepare. */
will_status_t will_gaddr_query(const will_gaddr_space_t *space,
                               will_page_id_t page, will_page_entry_t *out);
/* The backing allocation record is an anchor in peer mode. query() additionally
 * exposes the local custody/forwarding hint; it never grants write authority. */
will_status_t will_gaddr_anchor(const will_gaddr_space_t *, will_page_id_t, will_page_entry_t *);
void will_gaddr_route_hook(will_gaddr_space_t *, void (*)(void *, will_page_id_t, will_page_entry_t *), void *);
will_status_t will_gaddr_free_bitmap(const will_gaddr_space_t *space,
                                     will_page_bitmap_t *out);

typedef void (*will_gaddr_done_t)(will_status_t result, will_page_id_t page,
                                  void *ctx);
/* Request on behalf of the calling node. The owner is implicit from the
 * authenticated session. Pass the entry read by query as a compare value.
 * OK means queued locally, including waiting for transport capacity. Callback OK means the decision was committed.
 * TIMEOUT / OFFLINE after enqueue can leave the outcome unknown. Re-query
 * the page and compare owner/generation before making a new request.
 * Callbacks run from poll or destroy, with the result passed by value.
 * Do not call poll or destroy recursively. */
will_status_t will_gaddr_request(will_gaddr_space_t *space, will_page_id_t page,
                                 bool claim, const will_page_entry_t *expected,
                                 uint16_t timeout_ms, will_gaddr_done_t done,
                                 void *ctx);

/* Managed page CAS. A nonzero size identifies an exclusively owned object.
 * Release is restricted to the current owner. Same callback rules as above. */
typedef enum { WILL_ADDR_FREE, WILL_ADDR_ALLOC, WILL_ADDR_MOVE } will_addr_op_t;
will_status_t will_gaddr_change(will_gaddr_space_t *, will_page_id_t,
                                will_addr_op_t, uint32_t bytes,
                                const will_page_entry_t *, uint16_t,
                                will_gaddr_done_t, void *);
/* True while a local directory request holds this page in a call slot. */
bool will_gaddr_local_pending(const will_gaddr_space_t *, will_page_id_t);
void will_gaddr_publication_check(will_gaddr_space_t *,
    bool (*check)(void *, uint8_t, will_resource_t), void *);
/* Pool-backed staging belongs to the call until PREPARE consumes it. */
void will_gaddr_staging(will_gaddr_space_t *, bool (*reserve)(void *, uint8_t),
                        void (*discard)(void *, uint8_t));
bool will_gaddr_staged(const will_gaddr_space_t *, const uint8_t *prepare);
uint64_t will_gaddr_queue_wait(const will_gaddr_space_t *);
uint32_t will_gaddr_page_size(const will_gaddr_space_t *);

uint64_t will_gaddr_deadline_ms(const will_gaddr_space_t *);
#endif
