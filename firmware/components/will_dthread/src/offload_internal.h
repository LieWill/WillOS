#pragma once
#include "willos/common/endian.h"
#include "willos/dthread/offload.h"

enum {
    V2 = 2,
    REQUEST_SIZE = 24,
    IDENTITY_SIZE = 84 + WILL_WCODE_BUILD_ID_BYTES,
    OUTCOME_SIZE = 32,
    OUTCOME_MAX = OUTCOME_SIZE + 12 + WILL_DTHREAD_VALUE_MAX
};
typedef struct {
    will_request_id_t request;
    will_epoch_t origin, target;
} will_job_key_t;
void will_offload_identity_wire(uint8_t *, const will_dthread_identity_t *);
size_t will_offload_encode_outcome(uint8_t *, will_job_key_t,
                                   const will_dthread_outcome_t *);
bool will_offload_decode_wire(will_job_key_t, const uint8_t *, size_t,
                              will_dthread_outcome_t *);
