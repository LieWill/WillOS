#include "memory_internal.h"
#include "willos/common/endian.h"
#include <string.h>

enum { HEADER_BYTES = 68 };
static const will_status_t codebook[] = {
    WILL_OK,           WILL_ERR_INVALID, WILL_ERR_BUSY,      WILL_ERR_OFFLINE,
    WILL_ERR_REJECTED, WILL_ERR_STALE,   WILL_ERR_NOT_FOUND, WILL_ERR_NO_SPACE,
};

static void encode(uint8_t *out, const memory_msg_t *msg) {
    const will_wdsm_token_t *token = &msg->token;
    const will_wdsm_stamp_t *stamp = &token->stamp;
    out[0] = msg->op;
    out[1] = token->holder;
    out[2] = stamp->physical_owner;
    out[3] = (uint8_t)stamp->page;
    out[4] = token->right;
    out[5] = 1;
    for (uint8_t code = 0; code < sizeof(codebook) / sizeof(codebook[0]);
         ++code)
        if (msg->status == codebook[code])
            out[5] = code;
    out[6] = out[7] = 0;
    will_write_le(out + 8, stamp->view, 4);
    will_write_le(out + 12, stamp->allocation, 4);
    will_write_le(out + 16, stamp->master_epoch, 8);
    will_write_le(out + 24, stamp->owner_epoch, 8);
    will_write_le(out + 32, token->holder_epoch, 8);
    will_write_le(out + 40, token->generation, 8);
    will_write_le(out + 48, token->revision, 4);
    will_write_le(out + 52, token->range.offset, 4);
    will_write_le(out + 56, token->range.length, 4);
    will_write_le(out + 60, msg->range.offset, 4);
    will_write_le(out + 64, msg->range.length, 4);
}

static size_t payload_bytes(const memory_msg_t *msg, bool response) {
    if ((response && msg->op == WDSM_FETCH && msg->status == WILL_OK) ||
        (!response && msg->op == WDSM_COMMIT))
        return msg->range.length;
    return 0;
}

static bool decode(const uint8_t *in, size_t size, bool response,
                   memory_msg_t *msg) {
    if (size < HEADER_BYTES || in[0] < WDSM_FETCH || in[0] > WDSM_RELEASE ||
        !will_member_bit(in[1]) || !will_member_bit(in[2]) || in[1] == in[2] ||
        in[3] >= WILL_TXN_RESOURCES || in[4] > WILL_WDSM_WRITE ||
        in[5] >= sizeof(codebook) / sizeof(codebook[0]) ||
        (!response && in[5]) || in[6] || in[7])
        return false;
    *msg = (memory_msg_t){
        .op = in[0],
        .status = codebook[in[5]],
        .token =
            {
                .holder = in[1],
                .holder_epoch = will_read_le(in + 32, 8),
                .right = in[4],
                .generation = will_read_le(in + 40, 8),
                .revision = will_read_le(in + 48, 4),
                .range = {will_read_le(in + 52, 4), will_read_le(in + 56, 4)},
                .stamp =
                    {
                        .physical_owner = in[2],
                        .page = in[3],
                        .view = will_read_le(in + 8, 4),
                        .allocation = will_read_le(in + 12, 4),
                        .master_epoch = will_read_le(in + 16, 8),
                        .owner_epoch = will_read_le(in + 24, 8),
                    },
            },
        .range = {will_read_le(in + 60, 4), will_read_le(in + 64, 4)},
    };
    return msg->range.length <= WILL_WDSM_BLOCK_BYTES &&
           msg->token.range.length <= WILL_WDSM_BLOCK_BYTES &&
           size == HEADER_BYTES + payload_bytes(msg, response);
}

static will_wcp_status_t send_direct(will_wdsm_memory_t *memory, bool response,
                                     will_node_id_t endpoint,
                                     const uint8_t *body, size_t size,
                                     will_request_id_t id, uint32_t *ticket) {
    will_wcp_node_status_t status;
    if (!will_wcp_node_status(memory->net, endpoint, &status) ||
        !status.online ||
        status.epoch != will_txn_view(memory->txn)->epoch[endpoint])
        return WILL_WCP_OFFLINE;
    const will_wcp_options_t options = {
        .priority = size > HEADER_BYTES ? WILL_WCP_P1 : WILL_WCP_P0,
        .reliable = true,
        .transaction = id,
    };
    return will_wcp_send(memory->net, endpoint,
                         response ? WILL_WCP_WDSM_RESULT : WILL_WCP_WDSM_REQ,
                         body, size, &options, NULL, NULL, ticket);
}

will_status_t memory_send(will_wdsm_memory_t *memory, memory_msg_t *msg,
                          const uint8_t *data, will_request_id_t id) {
    uint8_t body[HEADER_BYTES + WILL_WDSM_BLOCK_BYTES];
    encode(body, msg);
    size_t size = payload_bytes(msg, false);
    if (size)
        memcpy(body + HEADER_BYTES, data, size);
    switch (send_direct(memory, false, msg->token.stamp.physical_owner, body,
                        HEADER_BYTES + size, id, &memory->ticket)) {
    case WILL_WCP_OK:
        return WILL_OK;
    case WILL_WCP_BUSY:
        return WILL_ERR_BUSY;
    case WILL_WCP_OFFLINE:
        return WILL_ERR_OFFLINE;
    default:
        return WILL_ERR_IO;
    }
}

static bool same_request(const memory_msg_t *a, const memory_msg_t *b) {
    uint8_t left[HEADER_BYTES], right[HEADER_BYTES];
    encode(left, a);
    encode(right, b);
    return memcmp(left, right, sizeof(left)) == 0;
}

static bool receive(will_wcp_t *net, const will_wcp_message_t *frame,
                    void *ctx) {

    will_wdsm_memory_t *memory = ctx;
    memory_msg_t msg;
    bool response = frame->type == WILL_WCP_WDSM_RESULT;
    if (!frame->transaction ||
        !decode(frame->data, frame->length, response, &msg))
        return false;
    const will_wdsm_token_t *token = &msg.token;
    const will_wdsm_stamp_t *stamp = &token->stamp;
    will_node_id_t source = response ? stamp->physical_owner : token->holder;
    will_node_id_t target = response ? token->holder : stamp->physical_owner;
    will_wcp_node_status_t status;
    if (frame->peer != source || target != memory->local ||
        !will_wcp_node_status(net, source, &status) || !status.online ||
        status.epoch != will_txn_view(memory->txn)->epoch[source])
        return false;
    const will_member_view_t *view = will_txn_view(memory->txn);
    if (!will_txn_view_ready(memory->txn) ||
        stamp->master_epoch != view->epoch[memory->master] ||
        stamp->view != view->version || !token->holder_epoch ||
        token->holder_epoch != view->epoch[token->holder] ||
        !stamp->owner_epoch ||
        stamp->owner_epoch != view->epoch[stamp->physical_owner])
        return false;
    if (response) {
        if (memory->done && !memory->received &&
            memory->pending_id == frame->transaction)
            memory_result(memory, &msg, frame->data + HEADER_BYTES);
        return true;
    }

    memory_replay_t *replay = &memory->recent[token->holder];
    if (replay->holder_epoch != token->holder_epoch ||
        replay->id < frame->transaction) {
        replay->holder_epoch = token->holder_epoch;
        replay->id = frame->transaction;
        replay->request = msg;
        memory_perform(memory, &msg, frame->data + HEADER_BYTES,
                       frame->transaction, &replay->result, replay->bytes);
    } else if (replay->id != frame->transaction ||
               !same_request(&replay->request, &msg)) {
        return false;
    } else {
        will_wdsm_stamp_t live;
        if (!memory_stamp(memory, stamp->page, &live) ||
            !memory_same_stamp(&live, stamp))
            return false;
    }
    uint8_t body[HEADER_BYTES + WILL_WDSM_BLOCK_BYTES];
    encode(body, &replay->result);
    size_t bytes = payload_bytes(&replay->result, true);
    if (bytes)
        memcpy(body + HEADER_BYTES, replay->bytes, bytes);
    return send_direct(memory, true, token->holder, body, HEADER_BYTES + bytes,
                       frame->transaction, NULL) == WILL_WCP_OK;
}

bool memory_register(will_wdsm_memory_t *memory) {
    if (!will_wcp_register(memory->net, WILL_WCP_WDSM_REQ, receive, memory))
        return false;
    if (!will_wcp_register(memory->net, WILL_WCP_WDSM_RESULT, receive,
                           memory)) {
        will_wcp_register(memory->net, WILL_WCP_WDSM_REQ, NULL, NULL);
        return false;
    }
    return true;
}
