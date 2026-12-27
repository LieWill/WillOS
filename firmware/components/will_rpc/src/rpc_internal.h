#pragma once
#include "willos/rpc/wcp_rpc.h"
#include <stdlib.h>
#include <string.h>
enum { REQUEST_HEADER = 12, RESPONSE_HEADER = 5, PENDING_COUNT = 8 };

typedef struct {
    will_wcp_rpc_t *owner;
    uint8_t peer, response;
    uint32_t id, ticket;
    uint64_t deadline, epoch;
    will_wcp_rpc_done_t done;
    void *ctx;
} pending_t;

typedef struct {
    uint64_t epoch, object;
    uint32_t version, id;
    uint8_t key[WILL_RPC_APPLY_REQUEST_SIZE - 1];
    uint8_t reply[WILL_RPC_APPLY_REPLY_SIZE];
    will_wcp_rpc_result_t result;
} apply_record_t;

struct will_wcp_rpc {
    will_wcp_t *wcp;
    will_wcp_providers_t providers;
    apply_record_t *apply;
    pending_t pending[PENDING_COUNT];
    uint8_t buffer[WILL_WCP_MAX_MESSAGE];
    uint32_t next;
    uint64_t now;
    will_wcp_rpc_stats_t stats;
    bool closing;
};
will_wcp_type_t rpc_response_type(will_wcp_type_t request);
uint32_t rpc_checksum(const uint8_t *data, size_t length);
void rpc_complete(pending_t *, will_wcp_rpc_result_t, const uint8_t *, size_t);
bool rpc_response(will_wcp_rpc_t *, const will_wcp_message_t *);
