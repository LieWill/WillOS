#include "memory_internal.h"
#include <string.h>

static bool same_range(will_range_t a, will_range_t b) {
    return a.offset == b.offset && a.length == b.length;
}

static will_status_t slot_status(will_wdsm_memory_t *memory, unsigned index) {
    if (!memory || index >= WILL_WDSM_CACHE_SLOTS)
        return WILL_ERR_INVALID;
    memory_slot_t *slot = &memory->cache[index];
    if (!slot->loaded)
        return WILL_ERR_NOT_FOUND;
    will_wdsm_stamp_t live;
    if (slot->invalid || memory_now(memory) - slot->opened >= CACHE_LEASE_MS ||
        !memory_stamp(memory, slot->token.stamp.page, &live) ||
        !memory_same_stamp(&live, &slot->token.stamp)) {
        slot->invalid = true;
        return WILL_ERR_STALE;
    }
    return WILL_OK;
}

static will_status_t start(will_wdsm_memory_t *memory, unsigned index,
                           memory_msg_t request, will_wdsm_done_t done,
                           void *ctx) {
    if (!done)
        return WILL_ERR_INVALID;
    if (memory->done || memory->next == UINT32_MAX)
        return WILL_ERR_BUSY;
    for (unsigned i = 0; i < WILL_WDSM_CACHE_SLOTS; ++i)
        if (memory->cache[i].commit_id &&
            (request.op != WDSM_COMMIT || i != index))
            return WILL_ERR_BUSY;
    memory_slot_t *slot = &memory->cache[index];
    will_request_id_t id = request.op == WDSM_COMMIT ? slot->commit_id : 0;
    if (!id)
        id = ++memory->next;
    const uint8_t *data =
        request.op == WDSM_COMMIT
            ? slot->bytes + (request.range.offset - slot->token.range.offset)
            : NULL;
    will_status_t status = memory_send(memory, &request, data, id);
    if (status != WILL_OK)
        return status;
    if (request.op == WDSM_COMMIT)
        slot->commit_id = id;
    /* The owner can grant the range to another writer before we get a reply. */
    if (request.op == WDSM_RELEASE)
        slot->invalid = true;
    memory->pending_id = id;
    memory->request = request;
    memory->slot = index;
    memory->started = memory_now(memory);
    memory->received = false;
    memory->ctx = ctx;
    memory->done = done;
    return WILL_OK;
}

will_status_t will_wdsm_open(will_wdsm_memory_t *memory, unsigned index,
                             will_page_id_t page, will_range_t range,
                             will_wdsm_right_t right, will_wdsm_done_t done,
                             void *ctx) {
    if (!memory || index >= WILL_WDSM_CACHE_SLOTS ||
        page >= WILL_TXN_RESOURCES || !will_range_valid(range, UINT32_MAX) ||
        range.length > WILL_WDSM_BLOCK_BYTES ||
        (right != WILL_WDSM_READ && right != WILL_WDSM_WRITE))
        return WILL_ERR_INVALID;
    if (memory->cache[index].loaded)
        return WILL_ERR_BUSY;
    will_wdsm_stamp_t stamp;
    if (!memory_stamp(memory, page, &stamp))
        return WILL_ERR_OFFLINE;
    if (stamp.physical_owner == memory->local)
        return WILL_ERR_REJECTED;
    memory_msg_t request = {
        .op = WDSM_FETCH,
        .range = range,
        .token = {.stamp = stamp,
                  .holder = memory->local,
                  .holder_epoch = will_wcp_epoch(memory->net),
                  .right = right,
                  .range = range},
    };
    return start(memory, index, request, done, ctx);
}

static bool in_slot(const memory_slot_t *slot, will_range_t range) {
    return range.offset >= slot->token.range.offset &&
           will_range_valid(
               (will_range_t){range.offset - slot->token.range.offset,
                              range.length},
               slot->token.range.length);
}

will_status_t will_wdsm_cache_read(will_wdsm_memory_t *memory, unsigned index,
                                   will_range_t range, void *bytes) {
    will_status_t status = slot_status(memory, index);
    if (status != WILL_OK)
        return status;
    memory_slot_t *slot = &memory->cache[index];
    if (!bytes || !in_slot(slot, range))
        return WILL_ERR_INVALID;
    memcpy(bytes, slot->bytes + (range.offset - slot->token.range.offset),
           range.length);
    return WILL_OK;
}

will_status_t will_wdsm_cache_write(will_wdsm_memory_t *memory, unsigned index,
                                    will_range_t range, const void *bytes) {
    will_status_t status = slot_status(memory, index);
    if (status != WILL_OK)
        return status;
    memory_slot_t *slot = &memory->cache[index];
    if (!bytes || !in_slot(slot, range))
        return WILL_ERR_INVALID;
    if (slot->token.right != WILL_WDSM_WRITE)
        return WILL_ERR_REJECTED;
    if (slot->commit_id || (memory->done && memory->slot == index))
        return WILL_ERR_BUSY;
    memcpy(slot->bytes + (range.offset - slot->token.range.offset), bytes,
           range.length);
    if (!slot->dirty.length) {
        slot->dirty = range;
        return WILL_OK;
    }
    uint32_t end = range.offset + range.length;
    uint32_t previous_end = slot->dirty.offset + slot->dirty.length;
    if (range.offset < slot->dirty.offset)
        slot->dirty.offset = range.offset;
    slot->dirty.length =
        (end > previous_end ? end : previous_end) - slot->dirty.offset;
    return WILL_OK;
}

will_status_t will_wdsm_flush(will_wdsm_memory_t *memory, unsigned index,
                              will_wdsm_done_t done, void *ctx) {
    will_status_t status = slot_status(memory, index);
    if (status != WILL_OK)
        return status;
    const memory_slot_t *slot = &memory->cache[index];
    if (!slot->dirty.length)
        return WILL_ERR_INVALID;
    return start(memory, index,
                 (memory_msg_t){.op = WDSM_COMMIT,
                                .token = slot->token,
                                .range = slot->dirty},
                 done, ctx);
}

will_status_t will_wdsm_close(will_wdsm_memory_t *memory, unsigned index,
                              will_wdsm_done_t done, void *ctx) {
    will_status_t status = slot_status(memory, index);
    if (status != WILL_OK)
        return status;
    const memory_slot_t *slot = &memory->cache[index];
    if (slot->dirty.length)
        return WILL_ERR_BUSY;
    return start(memory, index,
                 (memory_msg_t){.op = WDSM_RELEASE, .token = slot->token}, done,
                 ctx);
}

will_status_t will_wdsm_discard(will_wdsm_memory_t *memory, unsigned index) {
    if (!memory || index >= WILL_WDSM_CACHE_SLOTS)
        return WILL_ERR_INVALID;
    if (memory->done && memory->slot == index)
        return WILL_ERR_BUSY;
    memory->cache[index] = (memory_slot_t){0};
    return WILL_OK;
}

void memory_result(will_wdsm_memory_t *memory, const memory_msg_t *response,
                   const uint8_t *data) {
    const memory_msg_t *request = &memory->request;
    /* Check arrival time here. A timely result can wait for service poll. */
    if (memory_now(memory) - memory->started >= OP_TIMEOUT_MS ||
        request->op != response->op ||
        !same_range(request->range, response->range) ||
        !same_range(request->token.range, response->token.range) ||
        request->token.right != response->token.right ||
        !memory_same_stamp(&request->token.stamp, &response->token.stamp))
        return;
    if (response->status == WILL_OK) {
        if (!response->token.generation ||
            (request->op != WDSM_FETCH &&
             request->token.generation != response->token.generation) ||
            (request->op == WDSM_COMMIT &&
             response->token.revision != request->token.revision + 1u))
            return;
        if (request->op == WDSM_FETCH)
            memcpy(memory->cache[memory->slot].bytes, data,
                   response->range.length);
    }
    memory->response = *response;
    memory->received = true;
}

void will_wdsm_memory_poll(will_wdsm_memory_t *memory, uint64_t now) {
    if (!memory || now < memory->now)
        return;
    memory->now = now;
    ownership_poll(memory);
    now = memory_now(memory);
    if (!memory->done)
        return;
    will_wdsm_stamp_t stamp;
    will_status_t status;
    if (!memory_stamp(memory, memory->request.token.stamp.page, &stamp) ||
        !memory_same_stamp(&stamp, &memory->request.token.stamp))
        status = WILL_ERR_OFFLINE;
    else if (memory->request.op == WDSM_FETCH &&
             now - memory->started >= CACHE_LEASE_MS)
        status = WILL_ERR_TIMEOUT;
    else if (memory->received)
        status = memory->response.status;
    else if (now - memory->started >= OP_TIMEOUT_MS)
        status = WILL_ERR_TIMEOUT;
    else
        return;
    memory_slot_t *slot = &memory->cache[memory->slot];
    if (status == WILL_OK) {
        if (memory->request.op == WDSM_FETCH) {
            slot->token = memory->response.token;
            slot->opened = memory->started;
            slot->loaded = true;
            slot->invalid = false;
        } else if (memory->request.op == WDSM_COMMIT) {
            slot->token.revision = memory->response.token.revision;
            slot->dirty = (will_range_t){0};
            slot->commit_id = 0;
        } else {
            *slot = (memory_slot_t){0};
        }
    } else if (status == WILL_ERR_OFFLINE || status == WILL_ERR_STALE) {
        slot->invalid = true;
    } else if (memory->request.op == WDSM_COMMIT &&
               status != WILL_ERR_TIMEOUT) {
        slot->commit_id = 0;
    }
    /* Cancel the outstanding direct request. */
    will_wcp_cancel(memory->net, memory->ticket);
    memory->ticket = 0;
    will_wdsm_done_t done = memory->done;
    memory->done = NULL;
    done(status, memory->ctx);
}
