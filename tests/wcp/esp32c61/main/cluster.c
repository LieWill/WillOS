#include "cluster.h"
#include <inttypes.h>
#include <stdio.h>

bool cluster_init(cluster_test_t *test, will_wcp_t *net, uint8_t master,
                  will_node_mask_t roster) {
    will_txn_config_t config = {.master = master, .roster = roster};
    *test = (cluster_test_t){.local = will_wcp_local_id(net),
                             .txn = will_txn_create(net, &config)};
    test->address_space =
        will_gaddr_create(net, test->txn, 0, CLUSTER_PAGE_SIZE);
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        if (id != master && (roster & will_member_bit(id))) {
            test->target = id;
            break;
        }
    }
    return test->address_space != NULL;
}

void cluster_destroy(cluster_test_t *test) {
    test->finished = true;
    will_gaddr_destroy(test->address_space);
    will_txn_destroy(test->txn);
}

static void finish(cluster_test_t *test, const char *result) {
    test->finished = true;
    printf("cluster,result,%u,%s\n", test->local, result);
}

static void completed(will_status_t status, will_page_id_t page, void *ctx) {
    cluster_test_t *test = ctx;
    test->pending = false;
    if (test->finished)
        return;
    if (status == WILL_ERR_OFFLINE || status == WILL_ERR_BUSY) {
        test->retry = test->sent + 100;
        return;
    }
    if (status != WILL_OK || page != 0) {
        printf("cluster,address_error,%u,%d\n", test->local, status);
        finish(test, "FAIL");
        return;
    }
    ++test->confirmed;
}

void cluster_tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)net;
    cluster_test_t *test = ctx;
    will_txn_poll(test->txn, now);
    will_gaddr_poll(test->address_space, now);
    if (test->finished)
        return;
    if (!test->start)
        test->start = now;
    if (now - test->start > 90000) {
        finish(test, "FAIL");
        return;
    }
    will_page_entry_t entry;
    if (will_gaddr_query(test->address_space, 0, &entry) != WILL_OK ||
        entry.state == WILL_PAGE_RESERVED || entry.state == WILL_PAGE_RELEASING)
        return;
    const bool requester = test->local == test->target;
    if (entry.generation > test->stage) {
        if (entry.generation != test->stage + 1u ||
            entry.owner != (test->stage ? 0 : test->target)) {
            finish(test, "FAIL");
            return;
        }
        ++test->stage;
        printf("cluster,applied,%u,%u,%u,%" PRIu64 "\n", test->local,
               test->stage, entry.owner, requester ? now - test->sent : 0);
    }
    if (test->stage == 2) {
        if (!requester || test->confirmed == 2) {
            test->passed = true;
            finish(test, "PASS");
        }
        return;
    }
    if (requester && !test->pending && test->stage == test->confirmed &&
        now >= test->retry) {
        test->sent = now;
        will_status_t status =
            will_gaddr_request(test->address_space, 0, test->stage == 0, &entry,
                               3000, completed, test);
        if (status == WILL_OK)
            test->pending = true;
        else if (status == WILL_ERR_BUSY || status == WILL_ERR_OFFLINE)
            test->retry = now + 100;
        else
            finish(test, "FAIL");
    }
}
