#include "txn_internal.h"

bool will_txn_get(const will_txn_t *txn, uint8_t resource,
                  will_resource_t *out) {
    if (!txn || !out || !txn->store_ready || resource >= WILL_TXN_RESOURCES)
        return false;
    if (txn->local != txn->config.master &&
        (!will_member_ready(txn->members) ||
         (txn->state == WILL_TXN_PREPARING && resource == txn->resource)))
        return false;
    *out = txn->entries[resource];
    return true;
}
bool txn_plan(will_txn_t *txn, uint8_t page, uint8_t owner, uint32_t generation,
              uint32_t ownership, uint32_t bytes) {
    if (page >= WILL_TXN_RESOURCES ||
        (owner && !(txn->config.roster & will_member_bit(owner))))
        return false;
    will_resource_t old = txn->entries[page];
    if (old.generation != generation || old.ownership != ownership ||
        old.owner == owner || (old.owner && old.bytes != bytes) ||
        (bytes && !txn->participant.prepare))
        return false;
    if (old.owner && owner) {
        if (!bytes || ownership == UINT32_MAX)
            return false;
        txn->next = (will_resource_t){owner, generation, ownership + 1, bytes};
    } else {
        if (generation == UINT32_MAX)
            return false;
        txn->next = (will_resource_t){owner, generation + 1, owner && bytes,
                                      owner ? bytes : 0};
    }
    return true;
}

bool will_txn_participant(will_txn_t *txn,
                          const will_txn_participant_t *hooks) {
    if (!txn)
        return false;
    if (hooks) {
        if (txn->participant.prepare || !hooks->prepare || !hooks->progress ||
            !hooks->finish || txn->state == WILL_TXN_PREPARING)
            return false;
        txn->participant = *hooks;
    } else {
        if (txn->staged)
            txn->failed = true;
        txn->staged = false;
        txn->participant = (will_txn_participant_t){0};
    }
    return true;
}

bool txn_stage(will_txn_t *txn) {
    will_resource_t old = txn->entries[txn->resource];
    if (!old.bytes && !txn->next.bytes)
        return true;
    txn->staged = txn->participant.prepare(txn->participant.ctx, txn->sequence,
                                           txn->resource, old, txn->next);
    return txn->staged;
}

void txn_finish(will_txn_t *txn) {
    if (!txn->staged)
        return;
    txn->staged = false;
    txn->participant.finish(txn->participant.ctx, txn->entries[txn->resource]);
}

bool will_txn_view_ready(const will_txn_t *txn) {
    return txn && will_member_ready(txn->members);
}

bool will_txn_pending(const will_txn_t *txn, uint8_t resource,
                      will_resource_t *current, uint8_t *next_owner) {
    if (!current || !next_owner || !will_txn_view_ready(txn) ||
        txn->state != WILL_TXN_PREPARING || resource != txn->resource ||
        txn->version != will_txn_view(txn)->version)
        return false;
    *current = txn->entries[resource];
    *next_owner = txn->owner;
    return true;
}
