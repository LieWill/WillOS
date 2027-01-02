#include "willos/protocol/wcp_wire.h"

#include "willos/common/endian.h"

uint64_t will_wcp_read_le(const uint8_t *bytes, unsigned width) {
    return will_read_le(bytes, width);
}

void will_wcp_write_le(uint8_t *bytes, uint64_t value, unsigned width) {
    will_write_le(bytes, value, width);
}

static bool valid(const will_wcp_header_t *h, size_t header) {
    if (!h->type || h->type == 28 || h->type == 29 || h->type >= WILL_WCP_TYPE_COUNT || (h->flags & ~63u) ||
        (h->flags & 3) == 3 || !h->src || h->src > WILL_WCP_MAX_NODES ||
        !h->dst || h->dst > WILL_WCP_MAX_NODES || h->src == h->dst ||
        !h->epoch || !h->sequence || !h->count || h->count > 64 ||
        h->fragment >= h->count)
        return false;
    /* Authenticate the negotiated feedback extension before interpreting it.
     * It may occupy residual final-fragment space or ride on ACK/NACK/WINDOW. */
    if (h->flags & (WILL_WCP_PIGGYBACK | WILL_WCP_BUNDLE)) {
        bool feedback = h->type == WILL_WCP_ACK || h->type == WILL_WCP_NACK ||
                        h->type == WILL_WCP_WINDOW;
        if (header == WILL_WCP_HEADER || !(h->flags & WILL_WCP_AUTH) ||
            (feedback ? h->count != 1 :
             (h->type <= WILL_WCP_TIME || !(h->flags & WILL_WCP_RELIABLE) ||
              h->fragment + 1 != h->count))) return false;
    }
    if (h->type <= WILL_WCP_TIME && (h->count != 1 || (h->flags & 7)))
        return false;
    if (h->type != WILL_WCP_JOIN && !h->target_epoch)
        return false;
    size_t payload_limit = WILL_WCP_MAX_FRAME - header -
                           ((h->flags & WILL_WCP_AUTH) ? WILL_WCP_TAG : 0);
    if (h->length > payload_limit || h->stride > payload_limit)
        return false;
    if (h->count == 1)
        return !h->stride;
    return (h->flags & WILL_WCP_RELIABLE) && h->stride && h->length &&
           h->length <= h->stride &&
           (h->fragment + 1 == h->count || h->length == h->stride) &&
           (size_t)(h->count - 1) * h->stride < WILL_WCP_MAX_MESSAGE &&
           (size_t)h->fragment * h->stride + h->length <= WILL_WCP_MAX_MESSAGE;
}

static bool encode_header(uint8_t *out, size_t size, const will_wcp_header_t *h,
                          size_t wire_header) {
    if (!out || size < WILL_WCP_HEADER || !h || !valid(h, wire_header))
        return false;
    out[0] = 'W';
    out[1] = 'C';
    out[2] = WILL_WCP_VERSION;
    out[3] = h->type;
    out[4] = h->flags;
    out[5] = h->src;
    out[6] = h->dst;
    out[7] = WILL_WCP_HEADER;
    will_wcp_write_le(out + 8, h->sequence, 4);
    will_wcp_write_le(out + 12, h->transaction, 4);
    will_wcp_write_le(out + 16, h->epoch, 8);
    will_wcp_write_le(out + 24, h->target_epoch, 8);
    out[32] = h->fragment;
    out[33] = h->count;
    will_wcp_write_le(out + 34, h->length, 2);
    will_wcp_write_le(out + 36, h->stride, 2);
    out[38] = out[39] = 0;
    return true;
}

bool will_wcp_encode(uint8_t *out, size_t size, const will_wcp_header_t *h) {
    return encode_header(out, size, h, WILL_WCP_HEADER);
}

bool will_wcp_encode_compact_header(uint8_t *out, size_t size,
                                    const will_wcp_header_t *h) {
    return h && (h->flags & WILL_WCP_AUTH) &&
           encode_header(out, size, h, WILL_WCP_SHORT_HEADER + (h->count > 1 ? 4 : 0));
}

bool will_wcp_decode(const uint8_t *in, size_t size, will_wcp_header_t *h) {
    if (!in || !h || size < WILL_WCP_HEADER || size > WILL_WCP_MAX_FRAME ||
        in[0] != 'W' || in[1] != 'C' || in[2] != WILL_WCP_VERSION ||
        in[7] != WILL_WCP_HEADER || in[38] || in[39])
        return false;
    *h = (will_wcp_header_t){
        .type = in[3],
        .flags = in[4],
        .src = in[5],
        .dst = in[6],
        .sequence = will_wcp_read_le(in + 8, 4),
        .transaction = will_wcp_read_le(in + 12, 4),
        .epoch = will_wcp_read_le(in + 16, 8),
        .target_epoch = will_wcp_read_le(in + 24, 8),
        .fragment = in[32],
        .count = in[33],
        .length = will_wcp_read_le(in + 34, 2),
        .stride = will_wcp_read_le(in + 36, 2),
    };
    return valid(h, WILL_WCP_HEADER) &&
           size == WILL_WCP_HEADER + (size_t)h->length +
                       ((h->flags & WILL_WCP_AUTH) ? WILL_WCP_TAG : 0);
}

#include <string.h>

/* The tag covers the canonical header including both full boot epochs.
 * Epochs omitted on air are reconstructed from the authenticated session. */
size_t will_wcp_compact(uint8_t *frame, size_t size, const will_wcp_header_t *h) {
    if (!frame || !h || !(h->flags & WILL_WCP_AUTH) ||
        size != WILL_WCP_HEADER + h->length + (size_t)WILL_WCP_TAG ||
        h->type == WILL_WCP_JOIN || h->type == WILL_WCP_JOIN_REPLY)
        return size;
    frame[0] = WILL_WCP_SHORT;
    frame[1] = h->type;
    frame[2] = h->flags | (h->count > 1 ? 0x80 : 0);
    frame[3] = (h->src << 4) | h->dst;
    will_wcp_write_le(frame + 4, h->sequence, 4);
    will_wcp_write_le(frame + 8, h->transaction, 4);
    size_t header = WILL_WCP_SHORT_HEADER;
    if (h->count > 1) {
        frame[12] = h->fragment;
        frame[13] = h->count;
        will_wcp_write_le(frame + 14, h->stride, 2);
        header += 4;
    }
    memmove(frame + header, frame + WILL_WCP_HEADER, size - WILL_WCP_HEADER);
    return size - WILL_WCP_HEADER + header;
}

bool will_wcp_inspect(const uint8_t *frame, size_t size, will_wcp_header_t *h,
                      size_t *header) {
    if (!frame || !size || !h || !header)
        return false;
    if (size >= 24 && frame[0]=='W' && frame[1]=='B' && frame[2]==1) {
        size_t payload=will_wcp_read_le(frame+6,2);
        if ((frame[3]!=WILL_WCP_PAGE_LEASE && frame[3]!=WILL_WCP_P2P_TAKEN) ||
            !frame[4] || frame[4]>WILL_WCP_MAX_NODES || !frame[5] ||
            frame[5]>WILL_WCP_MAX_NODES-1 || size != 24+payload+frame[5]*(1+WILL_WCP_TAG)) return false;
        *h=(will_wcp_header_t){.type=frame[3],.flags=WILL_WCP_AUTH,.src=frame[4],
            .dst=0,.sequence=will_wcp_read_le(frame+8,4),.transaction=will_wcp_read_le(frame+12,4),
            .epoch=will_wcp_read_le(frame+16,8),.count=1,.length=payload};
        *header=24; return h->sequence && h->epoch;
    }
    if (frame[0] != WILL_WCP_SHORT) {
        *header = WILL_WCP_HEADER;
        return will_wcp_decode(frame, size, h);
    }
    if (size < WILL_WCP_SHORT_HEADER + WILL_WCP_TAG ||
        size > WILL_WCP_MAX_FRAME || !(frame[2] & WILL_WCP_AUTH) ||
        frame[1] == WILL_WCP_JOIN || frame[1] == WILL_WCP_JOIN_REPLY)
        return false;
    bool fragmented = frame[2] & 0x80;
    *header = WILL_WCP_SHORT_HEADER + (fragmented ? 4 : 0);
    if (size < *header + WILL_WCP_TAG || (fragmented && frame[13] < 2))
        return false;
    *h = (will_wcp_header_t){
        .type = frame[1], .flags = frame[2] & 0x7f,
        .src = frame[3] >> 4, .dst = frame[3] & 15,
        .sequence = will_wcp_read_le(frame + 4, 4),
        .transaction = will_wcp_read_le(frame + 8, 4),
        .fragment = fragmented ? frame[12] : 0,
        .count = fragmented ? frame[13] : 1,
        .stride = fragmented ? will_wcp_read_le(frame + 14, 2) : 0,
        .length = size - *header - WILL_WCP_TAG,
        .epoch = 1, .target_epoch = 1,
    };
    bool ok = valid(h, *header);
    h->epoch = h->target_epoch = 0;
    return ok;
}
