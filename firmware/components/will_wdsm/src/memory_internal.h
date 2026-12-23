#ifndef WILLOS_WDSM_MEMORY_INTERNAL_H
#define WILLOS_WDSM_MEMORY_INTERNAL_H

#include "willos/wdsm/memory.h"

enum { LEASE_MS = 2500, CACHE_LEASE_MS = 1800, OP_TIMEOUT_MS = 500 };
typedef enum { WDSM_FETCH = 1, WDSM_COMMIT, WDSM_RELEASE } memory_op_t;
typedef struct {
    will_wdsm_token_t token;
    will_range_t range;
    memory_op_t op;
    will_status_t status;
} memory_msg_t;

typedef struct {
    will_wdsm_owner_t *authority;
    uint8_t *bytes;
    will_version_t allocation;
} physical_t;

typedef struct {
    uint8_t bytes[WILL_WDSM_BLOCK_BYTES];
    will_wdsm_token_t token;
    uint64_t opened;
    will_range_t dirty;
    will_request_id_t commit_id;
    bool loaded, invalid;
} memory_slot_t;

typedef struct {
    will_epoch_t holder_epoch;
    will_request_id_t id;
    memory_msg_t request, result;
    uint8_t bytes[WILL_WDSM_BLOCK_BYTES];
} memory_replay_t;

struct will_wdsm_memory {
    will_wcp_t *net;
    will_txn_t *txn;
    will_gaddr_space_t *directory;
    will_node_id_t local, master;
    uint64_t now, started;
    will_request_id_t next, pending_id;
    uint32_t ticket;
    memory_msg_t request, response;
    will_wdsm_done_t done;
    void *ctx;
    unsigned slot;
    bool received;
    struct ownership *managed;
    physical_t pages[WILL_TXN_RESOURCES];
    memory_slot_t cache[WILL_WDSM_CACHE_SLOTS];
    memory_replay_t recent[WILL_WCP_MAX_NODES + 1];
};

/* ESP-NOW dispatches frames after WCP poll but before the service poll. */
static inline uint64_t memory_now(const will_wdsm_memory_t *memory) {
    return will_wcp_service_now_ms(memory->net, memory->now);
}

bool ownership_start(will_wdsm_memory_t *);
void ownership_poll(will_wdsm_memory_t *);
void ownership_stop(will_wdsm_memory_t *);
bool memory_stamp(will_wdsm_memory_t *memory, will_page_id_t page,
                  will_wdsm_stamp_t *out);
bool memory_same_stamp(const will_wdsm_stamp_t *, const will_wdsm_stamp_t *);
void memory_perform(will_wdsm_memory_t *, const memory_msg_t *, const uint8_t *,
                    will_request_id_t, memory_msg_t *, uint8_t *);
bool memory_register(will_wdsm_memory_t *);
will_status_t memory_send(will_wdsm_memory_t *, memory_msg_t *, const uint8_t *,
                          will_request_id_t);
void memory_result(will_wdsm_memory_t *, const memory_msg_t *, const uint8_t *);

#ifdef CONFIG_WILL_PMA_WINDOW
void will_fault_start(will_wdsm_memory_t *);
void will_fault_poll(will_wdsm_memory_t *);
bool ownership_pinned(const will_wdsm_memory_t *, unsigned);
bool will_fault_pinned(will_wdsm_memory_t *,unsigned);
void will_fault_stop(will_wdsm_memory_t *);
#endif
#endif
