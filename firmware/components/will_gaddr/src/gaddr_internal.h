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
    uint64_t arrived;
    bool queued, reply;
    will_status_t result;
} page_request_t;

struct will_gaddr_space {
    will_wcp_t *net;
    will_txn_t *txn;
    will_gaddr_t base;
    uint32_t page_size, ticket;
    will_node_id_t local, master, active;
    uint64_t now, deadline, queue_wait;
    uint8_t cursor;
    bool (*published)(void *, uint8_t, will_resource_t);
    void *publisher;
    will_epoch_t requested_master_epoch;
    will_request_id_t next_id;
    page_request_t pending, clients[WILL_WCP_MAX_NODES + 1];
    will_gaddr_done_t done;
    void *done_ctx;
    bool completed;
};

bool gaddr_register(will_gaddr_space_t *space);

#endif
