#include "certificate_internal.h"
#include "memory_internal.h"
#include <stdlib.h>
#include <string.h>

bool memory_same_stamp(const will_wdsm_stamp_t *a, const will_wdsm_stamp_t *b) {
    return a->physical_owner == b->physical_owner && a->page == b->page &&
           a->master_epoch == b->master_epoch &&
           a->owner_epoch == b->owner_epoch && a->view == b->view &&
           a->allocation == b->allocation;
}

bool memory_stamp(will_wdsm_memory_t *memory, will_page_id_t page,
                  will_wdsm_stamp_t *out) {
    will_page_entry_t entry;
    if (will_gaddr_query(memory->directory, page, &entry) != WILL_OK ||
        entry.state != WILL_PAGE_ALLOCATED || entry.bytes)
        return false;
    const will_member_view_t *view = will_txn_view(memory->txn);
    *out = (will_wdsm_stamp_t){
        .physical_owner = entry.owner,
        .page = page,
        .master_epoch = entry.master_epoch,
        .owner_epoch = view->epoch[entry.owner],
        .view = entry.view,
        .allocation = entry.generation,
    };
    return true;
}

will_wdsm_memory_t *will_wdsm_memory_create(will_wcp_t *net, will_txn_t *txn,
                                            will_gaddr_space_t *directory) {
    const will_member_view_t *view = will_txn_view(txn);
    if (!net || !view || !directory)
        return NULL;
    will_wdsm_memory_t *memory = calloc(1, sizeof(*memory));
    if (!memory)
        return NULL;
    memory->net = net;
    memory->txn = txn;
    memory->directory = directory;
    memory->local = will_wcp_local_id(net);
    memory->master = view->master;
    if (!ownership_start(memory)) {
        free(memory);
        return NULL;
    }
    if (!memory_register(memory)) {
        ownership_stop(memory);
        free(memory);
        return NULL;
    }
    return memory;
}

void will_wdsm_memory_destroy(will_wdsm_memory_t *memory) {
    if (!memory)
        return;
    ownership_stop(memory);
    will_wcp_register(memory->net, WILL_WCP_WDSM_REQ, NULL, NULL);
    will_wcp_register(memory->net, WILL_WCP_WDSM_RESULT, NULL, NULL);
    will_wcp_cancel(memory->net, memory->ticket);
    if (memory->done)
        memory->done(WILL_ERR_CANCELLED, memory->ctx);
    for (will_page_id_t page = 0; page < WILL_TXN_RESOURCES; ++page)
        will_wdsm_owner_destroy(memory->pages[page].authority);
    free(memory);
}

will_status_t will_wdsm_attach(will_wdsm_memory_t *memory, will_page_id_t page,
                               void *bytes, uint32_t size) {
    if (!memory || page >= WILL_TXN_RESOURCES || !bytes || !size)
        return WILL_ERR_INVALID;
    will_wdsm_stamp_t stamp;
    if (!memory_stamp(memory, page, &stamp))
        return WILL_ERR_OFFLINE;
    if (stamp.physical_owner != memory->local)
        return WILL_ERR_REJECTED;
    will_gaddr_t address;
    will_page_id_t last;
    uint32_t offset;
    if (!will_gaddr_page_base(memory->directory, page, &address) ||
        size - 1 > UINT64_MAX - address ||
        !will_gaddr_locate(memory->directory, address + size - 1u, &last,
                           &offset) ||
        last != page)
        return WILL_ERR_INVALID;
    physical_t *backing = &memory->pages[page];
    if (backing->bytes)
        return WILL_ERR_BUSY;
    if (backing->allocation == stamp.allocation)
        return WILL_ERR_STALE;
    if (!backing->authority)
        backing->authority = will_wdsm_owner_create(size);
    if (!backing->authority)
        return WILL_ERR_NO_SPACE;
    will_status_t status = wdsm_bind_extent(backing->authority, &stamp, size);
    if (status == WILL_OK) {
        backing->bytes = bytes;
        backing->allocation = stamp.allocation;
    }
    return status;
}

void will_wdsm_detach(will_wdsm_memory_t *memory, will_page_id_t page) {
    if (!memory || page >= WILL_TXN_RESOURCES)
        return;
    physical_t *backing = &memory->pages[page];
    if (backing->authority)
        will_wdsm_bind(backing->authority, NULL);
    backing->bytes = NULL;
}

will_status_t will_wdsm_local(will_wdsm_memory_t *memory, will_page_id_t page,
                              will_range_t range, void *bytes, bool write) {
    if (!memory || page >= WILL_TXN_RESOURCES || !bytes)
        return WILL_ERR_INVALID;
    physical_t *backing = &memory->pages[page];
    if (!backing->bytes)
        return WILL_ERR_NOT_FOUND;
    will_wdsm_stamp_t stamp;
    if (!memory_stamp(memory, page, &stamp) ||
        stamp.physical_owner != memory->local ||
        stamp.allocation != backing->allocation)
        return WILL_ERR_OFFLINE;
    will_wdsm_bind(backing->authority, &stamp);
    will_status_t status = will_wdsm_local_access(
        backing->authority, range, write ? WILL_WDSM_WRITE : WILL_WDSM_READ,
        memory_now(memory));
    if (status != WILL_OK)
        return status;
    if (write)
        memcpy(backing->bytes + range.offset, bytes, range.length);
    else
        memcpy(bytes, backing->bytes + range.offset, range.length);
    return WILL_OK;
}

typedef struct {
    uint8_t *backing;
    const uint8_t *input;
} copy_t;

static void apply(void *ctx, will_range_t range) {
    copy_t *copy = ctx;
    memcpy(copy->backing + range.offset, copy->input, range.length);
}

void memory_perform(will_wdsm_memory_t *memory, const memory_msg_t *msg,
                    const uint8_t *input, will_request_id_t id,
                    memory_msg_t *result, uint8_t *output) {
    *result = *msg;
    const will_wdsm_token_t *token = &msg->token;
    const will_wdsm_stamp_t *requested = &token->stamp;
    physical_t *backing = &memory->pages[requested->page];
    will_wdsm_stamp_t actual;
    if (!memory_stamp(memory, requested->page, &actual)) {
        result->status = WILL_ERR_OFFLINE;
        return;
    }
    if (actual.physical_owner != memory->local ||
        !memory_same_stamp(requested, &actual)) {
        result->status = WILL_ERR_STALE;
        return;
    }
    if (!backing->bytes || backing->allocation != actual.allocation) {
        result->status = WILL_ERR_NOT_FOUND;
        return;
    }
    will_wdsm_bind(backing->authority, &actual);
    if (msg->op == WDSM_FETCH) {
        result->status = will_wdsm_grant(
            backing->authority, token->holder, token->holder_epoch, msg->range,
            token->right, memory_now(memory), LEASE_MS, &result->token);
        if (result->status == WILL_OK)
            memcpy(output, backing->bytes + msg->range.offset,
                   msg->range.length);
    } else if (msg->op == WDSM_COMMIT) {
        copy_t copy = {backing->bytes, input};
        result->status = will_wdsm_commit(
            backing->authority, token, token->holder, token->holder_epoch,
            msg->range, id, memory_now(memory), apply, &copy,
            &result->token.revision);
    } else {
        result->status =
            will_wdsm_release(backing->authority, token, token->holder,
                              token->holder_epoch, memory_now(memory));
    }
}
