#pragma once
#include "willos/gaddr/gaddr.h"

enum { CLUSTER_PAGE_SIZE = 4096 };

typedef struct {
    will_txn_t *txn;
    will_gaddr_space_t *address_space;
    uint64_t start, sent, retry;
    uint8_t local, target, stage, confirmed;
    bool pending, finished, passed;
} cluster_test_t;

bool cluster_init(cluster_test_t *, will_wcp_t *, uint8_t master,
                  will_node_mask_t roster);
void cluster_tick(will_wcp_t *, uint64_t, void *);
void cluster_destroy(cluster_test_t *);
