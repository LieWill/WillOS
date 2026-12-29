#include "txn_internal.h"

static bool busy(const txn_slot_t *slot) {
    if (slot->notify_pending || slot->batch_decisions || slot->record.state == WILL_TXN_PREPARING)
        return true;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (slot->links[id].ticket)
            return true;
    return false;
}

txn_slot_t *txn_by_sequence(will_txn_t *txn, uint32_t sequence) {
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (txn->slots[i].record.sequence == sequence)
            return &txn->slots[i];
    return NULL;
}

const txn_slot_t *txn_by_page(const will_txn_t *txn, uint8_t page) {
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (txn->slots[i].page == page && busy(&txn->slots[i]))
            return &txn->slots[i];
    return NULL;
}

txn_slot_t *txn_slot(will_txn_t *txn, uint8_t page) {
    if (txn_by_page(txn, page))
        return NULL;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (!busy(&txn->slots[i]))
            return &txn->slots[i];
    return NULL;
}

bool will_txn_has_pending(const will_txn_t *txn) {
    if (txn)
        for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
            if (txn->slots[i].record.state == WILL_TXN_PREPARING)
                return true;
    return false;
}

bool will_txn_ready(const will_txn_t *txn) {
    if (!will_txn_view_ready(txn))
        return false;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (busy(&txn->slots[i]))
            return false;
    return true;
}

bool will_txn_page_ready(const will_txn_t *txn, will_page_id_t page) {
    if (!will_txn_view_ready(txn) || !will_txn_page_valid(page) || txn_by_page(txn, page))
        return false;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (!busy(&txn->slots[i]))
            return true;
    return false;
}

bool will_txn_get(const will_txn_t *txn, will_page_id_t page, will_resource_t *out) {
    if (!txn || !out || !txn->store_ready || txn->storage_failed ||
        !will_txn_page_valid(page))
        return false;
    if (txn->local != will_txn_view(txn)->leader.leader_id &&
        (!will_txn_view_ready(txn) ||
         will_txn_page_state(txn, page) == WILL_TXN_PREPARING))
        return false;
    *out = txn->entries[page];
    return true;
}

bool txn_plan(will_txn_t *txn, uint8_t page, uint8_t owner, uint32_t generation,
              uint32_t ownership, uint32_t bytes, will_resource_t *next) {
    if (!will_txn_page_valid(page) ||
        (txn->layout_bound && bytes > will_wcp_read_le(txn->layout + TXN_LAYOUT_PAGE_SIZE, 4)) ||
        (owner && !(txn->config.roster & will_member_bit(owner))))
        return false;
    if (will_txn_peer_pages(txn) && bytes != 4096) return false;
    will_resource_t old = txn->entries[page];
    if (old.generation != generation || old.ownership != ownership ||
        old.owner == owner || (old.owner && old.bytes != bytes) ||
        (bytes && !txn->participant.prepare))
        return false;
    if (old.owner && owner) {
        if (will_txn_peer_pages(txn)) return false; /* no legacy move in token mode */
        if (!bytes || ownership == UINT32_MAX)
            return false;
        *next = (will_resource_t){owner, generation, ownership + 1, bytes};
    } else {
        if (generation == UINT32_MAX)
            return false;
        *next = (will_resource_t){owner, generation + 1, owner && bytes,
                                  owner ? bytes : 0};
    }
    return true;
}

bool will_txn_participant(will_txn_t *txn, const will_txn_participant_t *hooks) {
    if (!txn)
        return false;
    if (hooks) {
        if (txn->participant.prepare || !hooks->prepare || !hooks->progress ||
            !hooks->finish || will_txn_has_pending(txn))
            return false;
        txn->participant = *hooks;
    } else {
        for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
            txn_slot_t *slot = &txn->slots[i];
            if (slot->staged)
                slot->failed = true;
            slot->staged = false;
        }
        txn->participant = (will_txn_participant_t){0};
    }
    txn->direct_capable = false;
    return true;
}

bool will_txn_direct_participant(will_txn_t *txn, const will_txn_participant_t *hooks) {
    if (!hooks || !will_txn_participant(txn, hooks))
        return false;
    txn->direct_capable = true;
    return true;
}

bool will_txn_direct_move(const will_txn_t *txn, uint32_t sequence, will_page_id_t page) {
    const txn_slot_t *s = txn && will_txn_page_valid(page) ? txn_by_page(txn, page) : NULL;
    return s && s->direct && s->record.state == WILL_TXN_PREPARING &&
           s->record.sequence == sequence;
}

bool txn_stage(txn_slot_t *slot) {
    will_txn_t *txn = slot->txn;
    will_resource_t old = txn->entries[slot->page];
    if (!old.bytes && !slot->next.bytes)
        return true;
    slot->staged = txn->participant.prepare(txn->participant.ctx,
        slot->record.sequence, slot->page, old, slot->next);
    return slot->staged;
}

void txn_finish(txn_slot_t *slot) {
    will_txn_t *txn = slot->txn;
    slot->vote_pending = false;
    txn->records[slot->page] = slot->record;
    txn->state = slot->record.state;
    if (!slot->staged)
        return;
    slot->staged = false;
    txn->participant.finish(txn->participant.ctx, slot->record.sequence,
                            slot->page, txn->entries[slot->page]);
}

bool will_txn_view_ready(const will_txn_t *txn) {
    return txn && txn->store_ready && !txn->storage_failed &&
           will_member_ready(txn->members);
}

bool will_txn_pending(const will_txn_t *txn, will_page_id_t page,
                      will_resource_t *current, uint8_t *next_owner) {
    if (!current || !next_owner || !will_txn_view_ready(txn) ||
        !will_txn_page_valid(page))
        return false;
    const txn_slot_t *slot = txn_by_page(txn, page);
    if (!slot || slot->record.state != WILL_TXN_PREPARING ||
        slot->record.version != will_txn_view(txn)->version)
        return false;
    *current = txn->entries[page];
    *next_owner = slot->next.owner;
    return true;
}

uint64_t will_txn_page_deadline(const will_txn_t *txn, will_page_id_t page) {
    const txn_slot_t *slot = txn && will_txn_page_valid(page) ? txn_by_page(txn, page) : NULL;
    return slot && slot->record.state == WILL_TXN_PREPARING ? slot->deadline : UINT64_MAX;
}

uint8_t will_txn_preparing_requester(const will_txn_t *txn, uint32_t sequence, will_page_id_t page) {
    const txn_slot_t *slot = txn ? txn_by_page(txn, page) : NULL;
    return slot && slot->record.sequence == sequence &&
           slot->record.state == WILL_TXN_PREPARING && slot->record.request_id
           ? slot->record.requester : 0;
}
