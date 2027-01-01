#ifndef WILLOS_GADDR_INTERNAL_H
#define WILLOS_GADDR_INTERNAL_H

#include "willos/gaddr/gaddr.h"

typedef struct {
    will_epoch_t source_epoch;
    will_request_id_t id;
    will_version_t view, generation, ownership;
    uint32_t bytes;
    will_page_id_t page;
    uint16_t timeout;
    will_addr_op_t op;
    uint64_t arrived, retry_at;
    uint32_t retry_progress;
    bool queued, reply, active, staged;
    will_status_t result;
} page_request_t;

enum { GADDR_CALLS = 2 };
typedef struct {
    uint32_t ticket;
    uint64_t deadline;
    will_epoch_t requested_master_epoch;
    page_request_t pending;
    will_gaddr_done_t done;
    void *done_ctx;
    bool completed, send_pending;
} gaddr_call_t;

struct will_gaddr_space {
    will_wcp_t *net;
    will_txn_t *txn;
    will_gaddr_t base;
    uint32_t page_size;
    will_node_id_t local;
    uint8_t page_shift; /* Validated power-of-two geometry, cached at creation. */
    uint64_t now, queue_wait;
    uint8_t cursor;
    bool was_leader;
    void (*route)(void *, will_page_id_t, will_page_entry_t *);
    void *route_ctx;
    bool (*published)(void *, uint8_t, will_resource_t);
    void *publisher;
    bool (*reserve)(void *, uint8_t);
    void (*discard)(void *, uint8_t);
    will_request_id_t next_id;
    gaddr_call_t calls[GADDR_CALLS];
    page_request_t clients[WILL_WCP_MAX_NODES + 1][GADDR_CALLS];
};

bool gaddr_register(will_gaddr_space_t *space);

#endif
