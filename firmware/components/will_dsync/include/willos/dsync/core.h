#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "willos/common/types.h"

enum { WILL_DSYNC_LANES = 4, WILL_DSYNC_OBJECTS = 4 };
typedef struct {
    uint8_t home;
    uint16_t object;
    uint64_t generation; /* nonzero externally fenced incarnation */
} will_dsync_ref_t;
typedef enum {
    WILL_DSYNC_SIGNAL = 1, WILL_DSYNC_WAIT_AFTER, WILL_DSYNC_LOCK,
    WILL_DSYNC_TRYLOCK, WILL_DSYNC_UNLOCK, WILL_DSYNC_QUERY, WILL_DSYNC_CANCEL,
} will_dsync_op_t;
typedef enum {
    WILL_DSYNC_READY = 1, WILL_DSYNC_SIGNALLED, WILL_DSYNC_GRANTED,
    WILL_DSYNC_RELEASED, WILL_DSYNC_QUEUED, WILL_DSYNC_BUSY,
    WILL_DSYNC_CANCELLED, WILL_DSYNC_STALE, WILL_DSYNC_UNKNOWN,
    WILL_DSYNC_OWNERDEAD, WILL_DSYNC_INVALID, WILL_DSYNC_RETIRED
} will_dsync_status_t;
typedef struct {
    will_dsync_ref_t ref;
    uint8_t lane;
    uint32_t seq;
    will_dsync_op_t op;
    uint64_t value, marker;
} will_dsync_request_t;
typedef struct {
    will_dsync_ref_t ref;
    uint8_t lane;
    uint32_t seq;
    will_dsync_status_t status;
    uint64_t value, marker;
} will_dsync_result_t;
typedef struct will_dsync_core will_dsync_core_t;
/* Single owner task; emit on another waiter's transition, never for the incoming
 * operation. Callback must copy values before returning and must not reenter core. */
typedef void (*will_dsync_emit_t)(void *ctx,uint8_t peer,uint64_t epoch,const will_dsync_result_t *);
will_dsync_core_t *will_dsync_core_create(uint8_t local,will_dsync_emit_t emit,void *ctx);
void will_dsync_core_destroy(will_dsync_core_t *);
/* Define ONLY an externally fenced/quiescent generation, never automatically
 * restore a prior generation on reboot. An existing object requires seal then
 * a strictly newer generation. Sealing is NOT evidence of a resource fence. */
bool will_dsync_core_define(will_dsync_core_t *,will_dsync_ref_t ref,bool mutex);
void will_dsync_core_seal(will_dsync_core_t *,will_dsync_ref_t ref);
/* Input peer and epoch must come from authenticated active transport identity.
 * One outstanding operation per (object, peer, epoch, lane). Next seq retires
 * previous terminal result; BUSY is a terminal trylock result. QUERY/CANCEL use
 * original seq. CANCEL may precede its operation and install a tombstone.
 * No automatic rebind after peer restart; define a fenced new generation.
 * UNLOCK marker must reflect completed WDSM publication as agreed by the app;
 * core only enforces monotonicity, cannot validate actual memory visibility. */
will_dsync_result_t will_dsync_core_receive(will_dsync_core_t *,uint8_t peer,uint64_t epoch,const will_dsync_request_t *);
