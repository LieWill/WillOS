#pragma once
#include "willos/common/types.h"
#include <stdbool.h>
#include <stddef.h>

enum {
    WILL_WCP_HEADER = 40,
    WILL_WCP_TAG = 16,
    WILL_WCP_MAX_NODES = WILL_NODE_CAPACITY,
    WILL_WCP_MAX_FRAME = 1470,
    WILL_WCP_MAX_MESSAGE = 8192
};
enum { WILL_WCP_RELIABLE = 4, WILL_WCP_AUTH = 8, WILL_WCP_PIGGYBACK = 16, WILL_WCP_BUNDLE = 32 };
typedef struct {
    uint8_t type, flags;
    will_node_id_t src, dst;
    uint8_t fragment, count;
    uint16_t length, stride;
    uint32_t sequence;
    will_request_id_t transaction;
    will_epoch_t epoch, target_epoch;
} will_wcp_header_t;
