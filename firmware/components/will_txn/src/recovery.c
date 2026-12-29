#include "txn_internal.h"

_Static_assert(12 + WILL_TXN_STORE_SIZE + 32 <= WILL_MEMBER_SNAPSHOT_MAX,
               "Directory exceeds member snapshot capacity");

enum {
    ENTRY_BYTES = 13,
    STORE_VERSION = 1,
    WAL_GROUP_VERSION = 2,
    WAL_GROUP_MAX = 3,
    STORE_SEQUENCE = 1 + WILL_MEMBER_LAYOUT_BYTES,
    STORE_HEADER = STORE_SEQUENCE + 8,
    STORE_CHECKSUM = 4,
    SNAPSHOT_PERIOD = 8,
    WAL_SLOTS = 2 * SNAPSHOT_PERIOD,
    WAL_CHANGE_BYTES = 1 + ENTRY_BYTES,
    WAL_BYTES = STORE_HEADER + WAL_CHANGE_BYTES + STORE_CHECKSUM,
    WAL_GROUP_BYTES = STORE_HEADER + 1 + WAL_GROUP_MAX * WAL_CHANGE_BYTES +
                      STORE_CHECKSUM,
    SNAPSHOT_BYTES = STORE_HEADER + WILL_TXN_STORE_SIZE + STORE_CHECKSUM
};

_Static_assert((unsigned)WILL_TXN_MAX_IN_FLIGHT <= WAL_GROUP_MAX, "WAL group too small");
_Static_assert(WAL_GROUP_BYTES <= SNAPSHOT_BYTES, "WAL group exceeds recovery buffer");

static const char *const snapshots[] = {"snap_a", "snap_b"};
static const char *const wal_keys[WAL_SLOTS] = {
    "wal_00", "wal_01", "wal_02", "wal_03", "wal_04", "wal_05", "wal_06", "wal_07",
    "wal_08", "wal_09", "wal_10", "wal_11", "wal_12", "wal_13", "wal_14", "wal_15"
};

static void encode_entry(uint8_t *data, will_resource_t entry) {
    data[0] = entry.owner;
    will_wcp_write_le(data + 1, entry.generation, 4);
    will_wcp_write_le(data + 5, entry.ownership, 4);
    will_wcp_write_le(data + 9, entry.bytes, 4);
}

/* FNV-1a64 over explicit bytes. Never hash native padding, pointers, active
 * moves, local forwarding hints or wall clocks. The generation sum cannot
 * overflow (256 x uint32_t). Recalculated once per mutation, not per ping. */
static uint64_t digest_bytes(uint64_t sum,const uint8_t *p,size_t n) {
    while(n--) sum=(sum^*p++)*UINT64_C(1099511628211);
    return sum;
}
bool will_txn_directory_digest(will_txn_t *t,uint64_t *revision,uint64_t *digest) {
    if (!t || !revision || !digest || !t->layout_bound || !will_txn_peer_pages(t) || t->storage_failed)
        return false;
    if (!t->digest_valid) {
        uint64_t h=UINT64_C(14695981039346656037),rev=0;
        uint8_t b[2+ENTRY_BYTES], roster[WILL_NODE_MASK_BYTES];
        will_wcp_write_le(roster,t->config.roster,sizeof(roster));
        h=digest_bytes(h,t->layout,sizeof(t->layout)); h=digest_bytes(h,roster,sizeof(roster));
        for (unsigned i=0;i<WILL_TXN_RESOURCES;++i) {
            will_wcp_write_le(b,i,2);encode_entry(b+2,t->entries[i]);
            h=digest_bytes(h,b,sizeof(b));rev+=t->entries[i].generation;
        }
        t->directory_revision=rev;t->directory_digest=h;t->digest_valid=true;
    }
    *revision=t->directory_revision;*digest=t->directory_digest;return true;
}

static bool decode_entry(will_node_mask_t roster, const uint8_t *data,
                         will_resource_t old, will_resource_t *out) {
    will_resource_t entry = {data[0], will_wcp_read_le(data + 1, 4),
                             will_wcp_read_le(data + 5, 4),
                             will_wcp_read_le(data + 9, 4)};
    if ((entry.owner && !(roster & will_member_bit(entry.owner))) ||
        !!entry.owner != (entry.generation & 1) ||
        entry.generation < old.generation ||
        !!entry.bytes != !!entry.ownership || (!entry.owner && entry.bytes))
        return false;
    if (entry.generation == old.generation &&
        (entry.bytes != old.bytes || entry.ownership < old.ownership ||
         (entry.ownership == old.ownership && entry.owner != old.owner)))
        return false;
    *out = entry;
    return true;
}

static void encode(const will_txn_t *txn, uint8_t *data) {
    for (unsigned index = 0; index < WILL_TXN_RESOURCES; ++index)
        encode_entry(data + index * ENTRY_BYTES, txn->entries[index]);
}

static bool decode(will_node_mask_t roster, will_resource_t *entries,
                   const uint8_t *data, uint32_t max_bytes) {
    /* First validate all entries; then publish them without an extra table
     * on the service stack. No intervening callbacks or state changes. */
    for (unsigned index = 0; index < WILL_TXN_RESOURCES; ++index) {
        will_resource_t decoded;
        if (!decode_entry(roster, data + index * ENTRY_BYTES, entries[index],
                          &decoded) || decoded.bytes > max_bytes)
            return false;
    }
    for (unsigned index = 0; index < WILL_TXN_RESOURCES; ++index)
        (void)decode_entry(roster, data + index * ENTRY_BYTES, entries[index],
                           &entries[index]);
    return true;
}

static uint32_t checksum(const uint8_t *data, size_t size) {
    uint32_t crc = UINT32_MAX;
    for (size_t index = 0; index < size; ++index) {
        crc ^= data[index];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
    }
    return ~crc;
}

static bool valid_record(const uint8_t *record, size_t length, size_t expected,
                         uint8_t version) {
    return length == expected && record[0] == version &&
           will_wcp_read_le(record + length - STORE_CHECKSUM, STORE_CHECKSUM) ==
               checksum(record, length - STORE_CHECKSUM);
}

static bool write_record(will_txn_t *txn, const char *key, uint8_t *record,
                         size_t size, uint64_t sequence, uint8_t version) {
    const will_txn_store_ops_t *store = &txn->store;
    record[0] = version;
    memcpy(record + 1, txn->layout, WILL_MEMBER_LAYOUT_BYTES);
    will_wcp_write_le(record + STORE_SEQUENCE, sequence, 8);
    size_t checksum_offset = size - STORE_CHECKSUM;
    will_wcp_write_le(record + checksum_offset, checksum(record, checksum_offset),
                      STORE_CHECKSUM);
    if (!store->write(store->ctx, key, record, size))
        return false;
    uint64_t start = store->now_us ? store->now_us(store->ctx) : 0;
    bool committed = store->commit(store->ctx);
    if (store->now_us) {
        uint64_t end = store->now_us(store->ctx);
        txn->commit_us = end >= start ? end - start : 0;
    }
    return committed;
}

static unsigned wal_index(uint64_t sequence) {
    return (sequence - 1) % WAL_SLOTS;
}

static bool load_store_into(will_txn_t *txn, const uint8_t *layout,
                            will_resource_t *entries, uint8_t *record) {
    const will_txn_store_ops_t *store = &txn->store;
    uint32_t max_bytes = will_wcp_read_le(layout + TXN_LAYOUT_PAGE_SIZE, 4);
    if (!max_bytes)
        return false;
    uint64_t sequence = 0;
    unsigned bad_slots = 0;
    bool first_snapshot_header = false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        size_t length = SNAPSHOT_BYTES;
        will_txn_store_result_t result =
            store->read(store->ctx, snapshots[slot], record, &length);
        if (result == WILL_TXN_STORE_MISSING)
            continue;
        if (result != WILL_TXN_STORE_OK)
            return false;
        if (!valid_record(record, length, SNAPSHOT_BYTES, STORE_VERSION)) {
            bad_slots |= 1u << slot;
            /* A damaged snapshot cannot supply directory data, but a
             * recognizable first B header constrains the bootstrap case. */
            first_snapshot_header |= slot == 1 && length == SNAPSHOT_BYTES &&
                record[0] == STORE_VERSION &&
                !memcmp(record + 1, layout, WILL_MEMBER_LAYOUT_BYTES) &&
                will_wcp_read_le(record + STORE_SEQUENCE, 8) == SNAPSHOT_PERIOD;
            continue;
        }
        uint64_t saved = will_wcp_read_le(record + STORE_SEQUENCE, 8);
        if (memcmp(record + 1, layout, WILL_MEMBER_LAYOUT_BYTES) || !saved ||
            saved % SNAPSHOT_PERIOD || (saved / SNAPSHOT_PERIOD) % 2 != slot)
            return false;
        if (saved > sequence) {
            memset(entries, 0, sizeof(txn->entries));
            if (!decode(txn->config.roster, entries, record + STORE_HEADER, max_bytes))
                return false;
            sequence = saved;
        }
    }
    if (!sequence) {
        if (bad_slots && (bad_slots != (1u << 1) || !first_snapshot_header))
            return false;
        size_t length = SNAPSHOT_BYTES;
        will_txn_store_result_t result =
            store->read(store->ctx, "directory", record, &length);
        if (result != WILL_TXN_STORE_MISSING &&
            (result != WILL_TXN_STORE_OK ||
             length != WILL_MEMBER_LAYOUT_BYTES + WILL_TXN_STORE_SIZE ||
             memcmp(record, layout, WILL_MEMBER_LAYOUT_BYTES) ||
             !decode(txn->config.roster, entries,
                     record + WILL_MEMBER_LAYOUT_BYTES, max_bytes)))
            return false;
    }
    uint64_t versions[WAL_SLOTS] = {0};
    uint8_t counts[WAL_SLOTS] = {0};
    uint8_t changes[WAL_SLOTS][WAL_GROUP_MAX][WAL_CHANGE_BYTES];
    uint64_t latest = sequence;
    for (unsigned slot = 0; slot < WAL_SLOTS; ++slot) {
        size_t length = WAL_GROUP_BYTES;
        will_txn_store_result_t result =
            store->read(store->ctx, wal_keys[slot], record, &length);
        if (result == WILL_TXN_STORE_MISSING)
            continue;
        if (result != WILL_TXN_STORE_OK || length < WAL_BYTES ||
            memcmp(record + 1, layout, WILL_MEMBER_LAYOUT_BYTES))
            return false;
        const uint8_t *body = record + STORE_HEADER;
        unsigned count = 1;
        if (record[0] == WAL_GROUP_VERSION) {
            count = *body++;
            if (count < 2 || count > WAL_GROUP_MAX ||
                !valid_record(record, length,
                              STORE_HEADER + 1 + count * WAL_CHANGE_BYTES +
                                  STORE_CHECKSUM, WAL_GROUP_VERSION))
                return false;
        } else if (!valid_record(record, length, WAL_BYTES, STORE_VERSION)) {
            return false;
        }
        uint64_t saved = will_wcp_read_le(record + STORE_SEQUENCE, 8);
        if (!saved || wal_index(saved) != slot)
            return false;
        will_page_bitmap_t seen = {0};
        for (unsigned i = 0; i < count; ++i, body += WAL_CHANGE_BYTES) {
            uint8_t page = body[0];
            if (!will_txn_page_valid(page) || will_page_bitmap_test(&seen, page))
                return false;
            will_page_bitmap_set(&seen, page);
            memcpy(changes[slot][i], body, WAL_CHANGE_BYTES);
        }
        versions[slot] = saved;
        counts[slot] = count;
        if (saved > latest)
            latest = saved;
    }
    /* The first B snapshot is saved after record 8 and before record 9.
     * Without A there can be no WAL rotation in a single-snapshot failure.
     * Require the complete bootstrap history rather than treating the bad
     * snapshot as absent. The replay below checks every sequence from 1. */
    if ((bad_slots && !sequence && latest < SNAPSHOT_PERIOD) ||
        latest - sequence > WAL_SLOTS)
        return false;
    while (sequence < latest) {
        unsigned slot = wal_index(++sequence);
        if (versions[slot] != sequence)
            return false;
        for (unsigned i = 0; i < counts[slot]; ++i) {
            const uint8_t *change = changes[slot][i];
            uint8_t page = change[0];
            will_resource_t old = entries[page];
            will_resource_t next;
            if (!decode_entry(txn->config.roster, change + 1, old, &next) ||
                next.bytes > max_bytes || next.owner == old.owner ||
                (next.owner && old.owner
                     ? next.generation != old.generation ||
                           next.ownership - old.ownership != 1
                     : next.generation - old.generation != 1 ||
                           next.ownership != (next.owner && next.bytes)))
                return false;
            entries[page] = next;
        }
    }
    memcpy(txn->entries, entries, sizeof(txn->entries));
    txn->store_sequence = latest;
    return true;
}

static bool load_store(will_txn_t *txn, const uint8_t *layout) {
    will_resource_t *entries = calloc(WILL_TXN_RESOURCES, sizeof(*entries));
    uint8_t *record = malloc(SNAPSHOT_BYTES);
    bool ok = entries && record && load_store_into(txn, layout, entries, record);
    free(record);
    free(entries);
    return ok;
}

bool txn_load(will_txn_t *txn, const uint8_t *layout) {
    if (txn->use_store) {
        if (txn->storage_failed)
            return false;
        txn->storage_failed = !load_store(txn, layout);
        return !txn->storage_failed;
    }
    if (!txn->config.load)
        return true;
    uint8_t *data = calloc(1, WILL_TXN_STORE_SIZE);
    bool ok = data && txn->config.load(txn->config.ctx, data, WILL_TXN_STORE_SIZE) &&
              decode(txn->config.roster, txn->entries, data, UINT32_MAX);
    free(data);
    return ok;
}

bool txn_save_batch(will_txn_t *txn, const uint8_t *pages,
                    const will_resource_t *previous, unsigned count) {
    if (txn->storage_failed)
        return false;
    will_page_bitmap_t seen = {0};
    if (!count || count > WAL_GROUP_MAX || !pages || !previous)
        goto failed;
    for (unsigned i = 0; i < count; ++i) {
        if (!will_txn_page_valid(pages[i]) || will_page_bitmap_test(&seen, pages[i]))
            goto failed;
        will_page_bitmap_set(&seen, pages[i]);
    }
    if (!txn->use_store) {
        if (!txn->config.save)
            return true;
        uint8_t *data = malloc(WILL_TXN_STORE_SIZE);
        if (!data)
            goto failed;
        encode(txn, data);
        bool ok = txn->config.save(txn->config.ctx, data, WILL_TXN_STORE_SIZE);
        free(data);
        return ok;
    }
    uint64_t sequence = txn->store_sequence;
    if (sequence == UINT64_MAX)
        goto failed;
    /* Retain two snapshot periods of WAL. The snapshot must exclude every
     * tentative change in this batch; only the following atomic WAL group
     * publishes them. Sequence counts durable groups, not page decisions. */
    if (sequence && !(sequence % SNAPSHOT_PERIOD)) {
        uint8_t *snapshot = malloc(SNAPSHOT_BYTES);
        if (!snapshot)
            goto failed;
        encode(txn, snapshot + STORE_HEADER);
        for (unsigned i = 0; i < count; ++i)
            encode_entry(snapshot + STORE_HEADER + pages[i] * ENTRY_BYTES,
                         previous[i]);
        unsigned slot = (sequence / SNAPSHOT_PERIOD) % 2;
        bool saved = write_record(txn, snapshots[slot], snapshot, SNAPSHOT_BYTES,
                                  sequence, STORE_VERSION);
        free(snapshot);
        if (!saved)
            goto failed;
    }
    uint8_t record[WAL_GROUP_BYTES];
    uint8_t *body = record + STORE_HEADER;
    if (count > 1)
        *body++ = count;
    for (unsigned i = 0; i < count; ++i) {
        *body++ = pages[i];
        encode_entry(body, txn->entries[pages[i]]);
        body += ENTRY_BYTES;
    }
    ++sequence;
    if (!write_record(txn, wal_keys[wal_index(sequence)], record,
                      (size_t)(body - record) + STORE_CHECKSUM, sequence,
                      count == 1 ? STORE_VERSION : WAL_GROUP_VERSION))
        goto failed;
    txn->store_sequence = sequence;
    return true;

failed:
    txn->storage_failed = true;
    return false;
}

bool txn_save(will_txn_t *txn, uint8_t page, will_resource_t previous) {
    return txn_save_batch(txn, &page, &previous, 1);
}

will_txn_t *will_txn_create_with_store(will_wcp_t *net,
                                       const will_txn_config_t *config,
                                       const will_txn_store_ops_t *store) {
    if (!config || config->load || config->save || !store || !store->read ||
        !store->write || !store->commit)
        return NULL;
    return txn_create(net, config, store);
}

bool will_txn_storage_failed(const will_txn_t *txn) {
    return txn && txn->storage_failed;
}

uint64_t will_txn_commit_us(const will_txn_t *txn) {
    return txn ? txn->commit_us : 0;
}

size_t txn_snapshot(void *ctx, uint8_t *data, size_t capacity) {
    will_txn_t *txn = ctx;
    if (will_txn_has_pending(txn) || !txn->store_ready || txn->storage_failed ||
        capacity < 12 + WILL_TXN_STORE_SIZE)
        return SIZE_MAX;
    will_wcp_write_le(data, txn->master_epoch, 8);
    will_wcp_write_le(data + 8, txn->sequence, 4);
#if WILL_TXN_RESOURCES == 256
    // Canonical sparse full-directory snapshot. Free pages that were ever
    // allocated retain their nonzero generations, so stale references fence.
    if (capacity < 12 + 32 + WILL_TXN_STORE_SIZE)
        return SIZE_MAX;
    memset(data + 12, 0, 32);
    size_t used = 44;
    for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p) {
        if (!txn->entries[p].generation)
            continue;
        data[12 + p / 8] |= 1u << (p % 8);
        encode_entry(data + used, txn->entries[p]);
        used += ENTRY_BYTES;
    }
    // Stable short length enables the existing byte-delta protocol across
    // early allocations. Larger snapshots fall back to authenticated fulls.
    const size_t minimum = 44 + 12 * ENTRY_BYTES;
    if (used < minimum) {
        memset(data + used, 0, minimum - used);
        used = minimum;
    }
    return used;
#else
    encode(txn, data + 12);
    return 12 + WILL_TXN_STORE_SIZE;
#endif
}

static bool restore_directory(will_txn_t *txn, const uint8_t *data, size_t size) {
    uint32_t max_bytes = txn->layout_bound
        ? will_wcp_read_le(txn->layout + TXN_LAYOUT_PAGE_SIZE, 4) : UINT32_MAX;
#if WILL_TXN_RESOURCES == 256
    if (size < 44)
        return false;
    /* Validate all encoded and omitted entries before changing any entry. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        size_t pos = 44;
        for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p) {
            bool present = data[12 + p / 8] & (1u << (p % 8));
            const uint8_t zero[ENTRY_BYTES] = {0};
            if (present && (size - pos < ENTRY_BYTES ||
                            !will_wcp_read_le(data + pos + 1, 4)))
                return false;
            const uint8_t *body = present ? data + pos : zero;
            will_resource_t entry;
            if (!decode_entry(txn->config.roster, body, txn->entries[p], &entry) ||
                entry.bytes > max_bytes)
                return false;
            if (pass)
                txn->entries[p] = entry;
            pos += present ? ENTRY_BYTES : 0;
        }
        const size_t minimum = 44 + 12 * ENTRY_BYTES;
        if (pos < minimum) {
            if (size != minimum)
                return false;
            for (; pos < minimum; ++pos)
                if (data[pos])
                    return false;
        }
        if (pos != size)
            return false;
    }
    return true;
#else
    return size == 12 + WILL_TXN_STORE_SIZE &&
           decode(txn->config.roster, txn->entries, data + 12, max_bytes);
#endif
}

bool txn_restore(void *ctx, const uint8_t *data, size_t size) {
    will_txn_t *txn = ctx;
    if (size < 12 || txn->storage_failed)
        return false;
    uint64_t epoch = will_wcp_read_le(data, 8);
    uint32_t sequence = will_wcp_read_le(data + 8, 4);
    will_wcp_node_status_t status;
    if (!will_wcp_node_status(txn->net, will_txn_view(txn)->leader.leader_id,
                             &status) ||
        epoch != status.epoch ||
        (epoch == txn->master_epoch && sequence < txn->sequence) ||
        !restore_directory(txn, data, size))
        return false;
    txn->digest_valid=false;
    txn_recover_slots(txn, epoch, sequence);
    txn->master_epoch = epoch;
    txn->sequence = sequence;
    return true;
}
