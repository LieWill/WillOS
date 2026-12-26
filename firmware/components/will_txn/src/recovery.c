#include "txn_internal.h"
_Static_assert(12 + WILL_TXN_STORE_SIZE <= WILL_MEMBER_SNAPSHOT_MAX,
               "Directory exceeds member snapshot capacity");

static void encode(const will_txn_t *txn, uint8_t *data) {
    for (unsigned index = 0; index < WILL_TXN_RESOURCES; ++index, data += 13) {
        data[0] = txn->entries[index].owner;
        will_wcp_write_le(data + 1, txn->entries[index].generation, 4);
        will_wcp_write_le(data + 5, txn->entries[index].ownership, 4);
        will_wcp_write_le(data + 9, txn->entries[index].bytes, 4);
    }
}
static bool decode(will_txn_t *txn, const uint8_t *data) {
    will_resource_t entries[WILL_TXN_RESOURCES];
    for (unsigned index = 0; index < WILL_TXN_RESOURCES; ++index, data += 13) {
        uint32_t generation = will_wcp_read_le(data + 1, 4);
        if ((data[0] && !(txn->config.roster & will_member_bit(data[0]))) ||
            !!data[0] != (generation & 1) ||
            generation < txn->entries[index].generation)
            return false;
        uint32_t version = will_wcp_read_le(data + 5, 4);
        uint32_t bytes = will_wcp_read_le(data + 9, 4);
        const will_resource_t *old = &txn->entries[index];
        if (!!bytes != !!version || (!data[0] && bytes))
            return false;
        if (generation == old->generation &&
            (bytes != old->bytes || version < old->ownership ||
             (version == old->ownership && data[0] != old->owner)))
            return false;
        entries[index] = (will_resource_t){data[0], generation, version, bytes};
    }
    memcpy(txn->entries, entries, sizeof(entries));
    return true;
}
bool txn_load(will_txn_t *txn, const uint8_t *layout) {
    uint8_t data[WILL_TXN_STORE_SIZE] = {0};
    if (txn->store)
        return txn->store->load(layout, data, sizeof(data)) && decode(txn, data);
    return !txn->config.load ||
           (txn->config.load(txn->config.ctx, data, sizeof(data)) &&
            decode(txn, data));
}
bool txn_save(will_txn_t *txn) {
    if (!txn->config.save && !txn->store)
        return true;
    uint8_t data[WILL_TXN_STORE_SIZE];
    encode(txn, data);
    return txn->store ? txn->store->save(txn->layout, data, sizeof(data))
                      : txn->config.save(txn->config.ctx, data, sizeof(data));
}
size_t txn_snapshot(void *ctx, uint8_t *data, size_t capacity) {
    will_txn_t *txn = ctx;
    if (txn->state == WILL_TXN_PREPARING || capacity < 12 + WILL_TXN_STORE_SIZE)
        return SIZE_MAX;
    will_wcp_write_le(data, txn->master_epoch, 8);
    will_wcp_write_le(data + 8, txn->sequence, 4);
    encode(txn, data + 12);
    return 12 + WILL_TXN_STORE_SIZE;
}
bool txn_restore(void *ctx, const uint8_t *data, size_t size) {
    will_txn_t *txn = ctx;
    if (size != 12 + WILL_TXN_STORE_SIZE)
        return false;
    uint64_t epoch = will_wcp_read_le(data, 8);
    uint32_t sequence = will_wcp_read_le(data + 8, 4);
    will_wcp_node_status_t status;
    if (!will_wcp_node_status(txn->net, txn->config.master, &status) ||
        epoch != status.epoch ||
        (epoch == txn->master_epoch && sequence < txn->sequence) ||
        !decode(txn, data + 12))
        return false;
    /* A same-session snapshot may replace a lost COMMIT. Only the
     * exact staged transition proves this request was applied. */
    const will_resource_t *entry = &txn->entries[txn->resource];
    bool recovered = txn->state == WILL_TXN_PREPARING &&
        txn->master_epoch == epoch && txn->sequence == sequence &&
        entry->owner == txn->next.owner && entry->bytes == txn->next.bytes &&
        entry->generation == txn->next.generation &&
        entry->ownership == txn->next.ownership;
    txn->master_epoch = epoch;
    txn->sequence = sequence;
    txn->state = recovered ? WILL_TXN_COMMITTED : WILL_TXN_IDLE;
    txn_finish(txn);
    return true;
}
