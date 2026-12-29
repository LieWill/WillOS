#include "offload_internal.h"
#include <string.h>

/* Protocol v2 has its own stable code points; not the native status enum. */
static const will_status_t status_code[] = {WILL_OK,
                                            WILL_ERR_INVALID,
                                            WILL_ERR_BUSY,
                                            WILL_ERR_OFFLINE,
                                            WILL_ERR_REJECTED,
                                            WILL_ERR_STALE,
                                            WILL_ERR_NOT_FOUND,
                                            WILL_ERR_NO_SPACE,
                                            WILL_ERR_TIMEOUT,
                                            WILL_ERR_CANCELLED,
                                            WILL_ERR_IO,
                                            WILL_ERR_UNSUPPORTED};

static uint8_t pack_status(will_status_t s) {
    for (unsigned i = 0; i < sizeof(status_code) / sizeof(status_code[0]); ++i)
        if (s == status_code[i])
            return i;
    return 10; /* unknown local application errors cannot invent wire codes */
}

void will_offload_identity_wire(uint8_t *b, const will_dthread_identity_t *i) {
    will_write_le(b, i->page, 4);
    will_write_le(b + 4, i->page_version, 4);
    will_write_le(b + 8, i->offset, 4);
    will_write_le(b + 12, i->schema, 4);
    will_write_le(b + 16, i->abi, 2);
    b[18] = i->returns;
    b[19] = 1; /* call ABI */
    memcpy(b + 20, i->digest, 32);
    memcpy(b + 52, i->layout, 32);
    memcpy(b + 84, i->build, WILL_WCODE_BUILD_ID_BYTES);
}

size_t will_offload_encode_outcome(uint8_t *b, will_job_key_t k,
                                   const will_dthread_outcome_t *r) {
    size_t n = OUTCOME_SIZE;
    memset(b, 0, n);
    b[0] = V2;
    b[1] = pack_status(r->status);
    b[2] = r->terminal;
    b[3] = r->value.kind;
    b[4] = r->value.count;
    b[5] = pack_status(r->error);
    will_write_le(b + 8, k.request, 4);
    will_write_le(b + 12, k.origin, 8);
    will_write_le(b + 20, k.target, 8);
    will_write_le(b + 28, r->thread, 4);
    if (r->value.kind == WILL_DTHREAD_REF) {
        will_write_le(b + n, r->value.ref.address, 8);
        will_write_le(b + n + 8, r->value.ref.generation, 4);
        n += 12;
    }
    memcpy(b + n, r->value.bytes, r->value.count);
    return n + r->value.count;
}

bool will_offload_decode_wire(will_job_key_t k, const uint8_t *b, size_t n,
                              will_dthread_outcome_t *out) {
    if (!out || !b || n < OUTCOME_SIZE || b[0] != V2 ||
        b[1] >= sizeof(status_code) / sizeof(status_code[0]) ||
        b[5] >= sizeof(status_code) / sizeof(status_code[0]) || b[6] || b[7] ||
        b[2] > WILL_DTHREAD_FAILED || b[3] > WILL_DTHREAD_REF ||
        b[4] > WILL_DTHREAD_VALUE_MAX || !k.request || !k.origin || !k.target ||
        will_read_le(b + 8, 4) != k.request ||
        will_read_le(b + 12, 8) != k.origin ||
        will_read_le(b + 20, 8) != k.target)
        return false;
    will_dthread_outcome_t r = {.status = status_code[b[1]],
                                .error = status_code[b[5]],
                                .terminal = b[2],
                                .thread = will_read_le(b + 28, 4),
                                .value = {.kind = b[3], .count = b[4]}};
    size_t at = OUTCOME_SIZE;
    if (r.terminal == WILL_DTHREAD_SUCCESS) {
        if (!r.thread || r.status != WILL_OK || r.error != WILL_OK ||
            r.value.kind == WILL_DTHREAD_NONE)
            return false;
    } else {
        if (r.value.kind != WILL_DTHREAD_NONE || r.value.count)
            return false;
        if (r.terminal == WILL_DTHREAD_PENDING && r.error != WILL_OK)
            return false;
        if (r.terminal == WILL_DTHREAD_FAILED &&
            (!r.thread || r.status != WILL_OK || r.error == WILL_OK ||
             r.error == WILL_ERR_CANCELLED))
            return false;
        if (r.terminal == WILL_DTHREAD_CANCELLED &&
            (!r.thread || r.status != WILL_OK || r.error != WILL_ERR_CANCELLED))
            return false;
    }
    if (r.value.kind == WILL_DTHREAD_REF) {
        if (n < at + 12)
            return false;
        r.value.ref.address = will_read_le(b + at, 8);
        r.value.ref.generation = will_read_le(b + at + 8, 4);
        if (!r.value.ref.generation)
            return false;
        at += 12;
    }
    if (n != at + r.value.count)
        return false;
    memcpy(r.value.bytes, b + at, r.value.count);
    *out = r;
    return true;
}

bool will_dthread_decode_outcome(const will_dthread_handle_t *h,
                                 const uint8_t *b, size_t n,
                                 will_dthread_outcome_t *out) {
    will_dthread_outcome_t r;
    if (!h || !out ||
        !will_offload_decode_wire(
            (will_job_key_t){h->request, h->caller_epoch, h->worker_epoch}, b,
            n, &r) ||
        (r.terminal == WILL_DTHREAD_SUCCESS && r.value.kind != h->code.returns))
        return false;
    *out = r;
    return true;
}
