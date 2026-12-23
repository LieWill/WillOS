#include "txn_internal.h"

static void sent(will_wcp_status_t result, void *ctx) {
    txn_link_t *link = ctx;
    link->ticket = 0;
    if (result != WILL_WCP_OK && result != WILL_WCP_CANCELLED &&
        !(link->txn->votes & will_member_bit(link->peer)))
        link->txn->failed = true;
}
will_wcp_status_t will_txn_begin(will_txn_t *txn, uint8_t resource,
                                 uint8_t owner, uint32_t expected,
                                 uint32_t timeout) {
    return will_txn_change(txn, resource, owner, expected, 0, 0, timeout);
}
will_wcp_status_t will_txn_change(will_txn_t *txn, uint8_t resource,
                                  uint8_t owner, uint32_t expected,
                                  uint32_t ownership, uint32_t bytes,
                                  uint32_t timeout) {
    return will_txn_request(txn, resource, owner, expected, ownership, bytes,
                            timeout, 0, 0);
}
will_wcp_status_t will_txn_request(will_txn_t *txn, uint8_t resource,
    uint8_t owner, uint32_t expected, uint32_t ownership, uint32_t bytes,
    uint32_t timeout, uint8_t requester, uint32_t request_id) {
    if (!txn || !timeout || resource >= WILL_TXN_RESOURCES)
        return WILL_WCP_INVALID;
    uint64_t now = will_wcp_service_now_ms(txn->net, txn->now);
    if (timeout > UINT64_MAX - now)
        return WILL_WCP_INVALID;
    if (txn->local != txn->config.master)
        return WILL_WCP_REJECTED;
    if (!will_member_ready(txn->members))
        return WILL_WCP_OFFLINE;
    if (!will_txn_ready(txn) || txn->sequence == UINT32_MAX)
        return WILL_WCP_BUSY;
    if (!txn_plan(txn, resource, owner, expected, ownership, bytes))
        return WILL_WCP_REJECTED;
    txn->version = will_txn_view(txn)->version;
    txn->state = WILL_TXN_PREPARING;
    txn->resource = resource;
    txn->owner = owner;
    txn->generation = expected;
    txn->votes = will_member_bit(txn->local);
    txn->failed = false;
    txn->requester = requester;
    txn->request_id = request_id;
    txn->deadline = now + timeout;
    uint8_t data[27];
    will_wcp_write_le(data + 18, timeout, 4);
    data[22] = requester;
    will_wcp_write_le(data + 23, request_id, 4);
    will_wcp_write_le(data, txn->version, 4);
    will_wcp_write_le(data + 4, expected, 4);
    data[8] = resource;
    data[9] = owner;
    will_wcp_write_le(data + 10, ownership, 4);
    will_wcp_write_le(data + 14, bytes, 4);
    will_wcp_options_t options = {.priority = WILL_WCP_P0,
                                  .reliable = true,
                                  .transaction = ++txn->sequence};
    if (!txn_stage(txn)) {
        txn->state = WILL_TXN_ABORTED;
        return WILL_WCP_REJECTED;
    }
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        if (id == txn->local || !(txn->config.roster & will_member_bit(id)))
            continue;
        txn_link_t *link = &txn->links[id];
        *link = (txn_link_t){.txn = txn, .peer = id};
        will_wcp_status_t result =
            will_wcp_send(txn->net, id, WILL_WCP_PREPARE, data, sizeof(data),
                          &options, sent, link, &link->ticket);
        if (result != WILL_WCP_OK) {
            txn_decide(txn, false);
            return result;
        }
    }
    return WILL_WCP_OK;
}
bool txn_prepare(will_txn_t *txn, const will_wcp_message_t *msg) {
    if (msg->length != 27 || msg->transaction <= txn->sequence ||
        txn->state == WILL_TXN_PREPARING)
        return false;
    uint32_t expected = will_wcp_read_le(msg->data + 4, 4);
    uint8_t resource = msg->data[8], owner = msg->data[9];
    if (!txn_plan(txn, resource, owner, expected,
                  will_wcp_read_le(msg->data + 10, 4),
                  will_wcp_read_le(msg->data + 14, 4)))
        return false;
    txn->deadline = will_wcp_service_now_ms(txn->net, txn->now) +
                    will_wcp_read_le(msg->data + 18, 4);
    txn->requester = msg->data[22];
    txn->request_id = will_wcp_read_le(msg->data + 23, 4);
    txn->sequence = msg->transaction;
    txn->version = will_txn_view(txn)->version;
    txn->generation = expected;
    txn->resource = resource;
    txn->owner = owner;
    txn->state = WILL_TXN_PREPARING;
    if (!txn_stage(txn)) {
        txn->state = WILL_TXN_ABORTED;
        return false;
    }
    will_wcp_options_t options = {.priority = WILL_WCP_P0,
                                  .reliable = true,
                                  .transaction = msg->transaction};
    if (will_wcp_send(txn->net, msg->peer, WILL_WCP_VOTE, msg->data, 4,
                      &options, NULL, NULL, NULL) != WILL_WCP_OK)
        return false;
    will_wcp_response_queued(txn->net);
    return true;
}
bool txn_vote(will_txn_t *txn, const will_wcp_message_t *msg) {
    if (msg->length != 4 || txn->state != WILL_TXN_PREPARING ||
        msg->transaction != txn->sequence ||
        txn->version != will_txn_view(txn)->version)
        return false;
    txn->votes |= will_member_bit(msg->peer);
    will_wcp_confirm(txn->net, txn->links[msg->peer].ticket);
    return true;
}
