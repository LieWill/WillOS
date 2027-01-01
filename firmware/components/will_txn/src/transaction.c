#include "txn_internal.h"

static const will_wcp_type_t types[] = {WILL_WCP_PREPARE, WILL_WCP_VOTE,
                                        WILL_WCP_COMMIT, WILL_WCP_ABORT,
                                        WILL_WCP_PREPARE_BATCH, WILL_WCP_VOTE_BATCH,
                                        WILL_WCP_DECISION_BATCH};
enum { BATCH_HEADER = 5, PREPARE_ENTRY = 27, VOTE_ENTRY = 4, DECISION_ENTRY = 11 };
static bool decision(will_txn_t *txn, const will_wcp_message_t *msg,
                     uint32_t version) {
    bool commit = msg->type == WILL_WCP_COMMIT;
    if (msg->length != (commit ? 10 : 5))
        return false;
    uint8_t page = msg->data[commit ? 9 : 4];
    if (!will_txn_page_valid(page))
        return false;
    txn_record_t *record = &txn->records[page];
    txn_slot_t *slot = txn_by_sequence(txn, msg->transaction);
    if (slot && slot->record.state == WILL_TXN_PREPARING) {
        if (slot->page != page || slot->record.version != version ||
            (commit && (slot->record.requester != msg->data[4] ||
             slot->record.request_id != will_wcp_read_le(msg->data + 5, 4))))
            return false;
        if (commit)
            txn_apply(slot);
        else
            slot->record.state = WILL_TXN_ABORTED;
        txn_finish(slot);
        return true;
    }
    if (record->sequence == msg->transaction && record->version == version) {
        if (!commit)
            return record->state == WILL_TXN_ABORTED;
        return record->state == WILL_TXN_COMMITTED &&
               record->requester == msg->data[4] &&
               record->request_id == will_wcp_read_le(msg->data + 5, 4);
    }
    if (commit || msg->transaction <= txn->snapshot_sequence ||
        (record->version == version && msg->transaction <= record->sequence) ||
        txn_by_page(txn, page))
        return false;
    /* An ABORT can overtake its PREPARE. Keep the page's sequence fence. */
    *record = (txn_record_t){.sequence = msg->transaction, .version = version,
                             .state = WILL_TXN_ABORTED};
    if (msg->transaction > txn->sequence)
        txn->sequence = msg->transaction;
    txn->state = WILL_TXN_ABORTED;
    return true;
}

/* Validate the entire envelope before touching any transaction. A semantic
 * failure in one entry NACKs the container, but independent valid entries
 * are still processed, and the leader reconciles failed decisions by VIEW. */
static bool receive_batch(will_txn_t *txn, const will_wcp_message_t *msg,
                          uint32_t version) {
    bool votes = msg->type == WILL_WCP_VOTE_BATCH;
    bool prepares = msg->type == WILL_WCP_PREPARE_BATCH;
    size_t stride = votes ? VOTE_ENTRY : prepares ? PREPARE_ENTRY : DECISION_ENTRY;
    if (msg->length < BATCH_HEADER)
        return false;
    unsigned count = msg->data[4];
    if (count < 2 || count > WILL_TXN_MAX_IN_FLIGHT ||
        msg->length != BATCH_HEADER + count * stride)
        return false;
    will_page_bitmap_t pages = {0};
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = msg->data + BATCH_HEADER + i * stride;
        uint32_t seq = will_wcp_read_le(entry, 4);
        if (!seq || (!i && seq != msg->transaction))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (seq == will_wcp_read_le(msg->data + BATCH_HEADER + j * stride, 4))
                return false;
        if (!votes) {
            uint8_t page = entry[prepares ? 8 : 5];
            if (!will_txn_page_valid(page) || will_page_bitmap_test(&pages, page))
                return false;
            will_page_bitmap_set(&pages, page);
        }
        if (!votes && !prepares &&
            (entry[4] > 1 || (!entry[4] &&
               (entry[6] || will_wcp_read_le(entry + 7, 4)))))
            return false;
    }
    bool ok = true;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = msg->data + BATCH_HEADER + i * stride;
        will_wcp_message_t single = *msg;
        uint8_t data[27] = {0};
        will_wcp_write_le(data, version, 4);
        single.data = data;
        single.transaction = will_wcp_read_le(entry, 4);
        if (votes) {
            single.type = WILL_WCP_VOTE;
            single.length = 4;
            ok = txn_vote(txn, &single) && ok;
        } else if (prepares) {
            single.type = WILL_WCP_PREPARE;
            single.length = sizeof(data);
            memcpy(data + 4, entry + 4, sizeof(data) - 4);
            ok = txn_prepare_deferred(txn, &single) && ok;
        } else {
            bool commit = entry[4];
            single.type = commit ? WILL_WCP_COMMIT : WILL_WCP_ABORT;
            single.length = commit ? 10 : 5;
            if (commit) {
                memcpy(data + 4, entry + 6, 5);
                data[9] = entry[5];
            } else
                data[4] = entry[5];
            ok = decision(txn, &single, version) && ok;
        }
    }
    return ok;
}

static bool receive(will_wcp_t *net, const will_wcp_message_t *msg, void *ctx) {
    (void)net;
    will_txn_t *txn = ctx;
    if (!msg->transaction || msg->length < 4 || !txn->store_ready ||
        txn->storage_failed)
        return false;
    uint32_t version = will_wcp_read_le(msg->data, 4);
    if (!will_member_matches(txn->members, msg->peer, version))
        return false;
    if (txn->local == txn->config.master)
        return msg->type == WILL_WCP_VOTE_BATCH ? receive_batch(txn, msg, version)
            : msg->type == WILL_WCP_VOTE && txn_vote(txn, msg);
    if (msg->peer != txn->config.master || !will_member_ready(txn->members))
        return false;
    if (msg->type == WILL_WCP_PREPARE_BATCH || msg->type == WILL_WCP_DECISION_BATCH)
        return receive_batch(txn, msg, version);
    if (msg->type == WILL_WCP_PREPARE)
        return txn_prepare(txn, msg);
    return decision(txn, msg, version);
}
static void changed(void *ctx, const will_member_view_t *view) {
    will_txn_t *txn = ctx;
    if (txn->config.changed)
        txn->config.changed(txn->config.ctx, view);
}
will_txn_t *txn_create(will_wcp_t *net, const will_txn_config_t *config,
                       const will_txn_store_ops_t *store) {
    if (!config || !net || !!config->load != !!config->save)
        return NULL;
    will_txn_t *txn = calloc(1, sizeof(*txn));
    if (!txn)
        return NULL;
    txn->config = *config;
    txn->net = net;
    txn->local = will_wcp_local_id(net);
    if (store)
        txn->store = *store;
    txn->use_store = store != NULL;
    txn->layout[1] = TXN_LAYOUT_VERSION | (WILL_NODE_MASK_BYTES==2 ? 0x40 : 0);
#if WILL_TXN_RESOURCES == 256
    will_wcp_write_le(txn->layout + 2, WILL_TXN_RESOURCES, 2);
#else
    txn->layout[2] = WILL_TXN_RESOURCES;
    txn->layout[3] = TXN_DIRECTORY_VERSION;
#endif
    txn->store_ready = !store || txn->local != config->master;
    if (txn->local == config->master) {
        txn->master_epoch = will_wcp_epoch(net);
        if (!store && !txn_load(txn, txn->layout)) {
            free(txn);
            return NULL;
        }
    }
    will_member_hooks_t hooks = {txn_snapshot, txn_restore, changed, txn};
    txn->members =
        will_member_create(net, config->master, config->roster, hooks);
    if (!txn->members) {
        free(txn);
        return NULL;
    }
    for (size_t index = 0; index < sizeof(types) / sizeof(types[0]); ++index) {
        if (!will_wcp_register(net, types[index], receive, txn)) {
            while (index)
                will_wcp_register(net, types[--index], NULL, NULL);
            will_member_destroy(txn->members);
            free(txn);
            return NULL;
        }
    }
    return txn;
}
will_txn_t *will_txn_create(will_wcp_t *net, const will_txn_config_t *config) {
    return txn_create(net, config, NULL);
}
bool will_txn_enable_peer_pages(will_txn_t *t) {
    if (!t || WILL_TXN_RESOURCES != 256 || t->layout_bound ||
        will_txn_view(t)->version || !will_wcp_secure(t->net)) return false;
    t->layout[1] = 6 | (WILL_NODE_MASK_BYTES==2 ? 0x40 : 0); /* allocator anchors, not live owners */
    return true;
}
bool will_txn_enable_transparent_peer_pages(will_txn_t *t) {
    if(!will_txn_enable_peer_pages(t))return false;
    t->layout[1]=7 | (WILL_NODE_MASK_BYTES==2 ? 0x40 : 0);
    return true;
}
bool will_txn_transparent_peer_pages(const will_txn_t *t) {
    return t && t->layout[1]==(7 | (WILL_NODE_MASK_BYTES==2 ? 0x40 : 0));
}
bool will_txn_peer_pages(const will_txn_t *t) {
    return t && (t->layout[1]==(6 | (WILL_NODE_MASK_BYTES==2 ? 0x40 : 0)) ||
                 will_txn_transparent_peer_pages(t));
}
bool will_txn_request_directory_sync(will_txn_t *t) {
    if (!t || !will_txn_peer_pages(t) || t->storage_failed || will_txn_has_pending(t)) return false;
    const will_member_view_t *v=will_txn_view(t);
    if (!v->version || !v->leader.leader_id || v->leader.leader_id==t->local) return false;
    /* Queue existing authenticated VIEW recovery (incremental when safe).
     * Its epoch, generation and snapshot CAS guards remain in force. */
    will_member_resync(t->members,v->leader.leader_id);
    return true;
}
bool will_txn_bind_layout(will_txn_t *txn, will_wcp_t *net, uint64_t base,
                          uint32_t page_size) {
    if (!txn || txn->net != net || !page_size || (will_txn_peer_pages(txn) && page_size != 4096) || txn->storage_failed)
        return false;
    uint8_t layout[WILL_MEMBER_LAYOUT_BYTES];
    memcpy(layout, txn->layout, sizeof(layout));
    will_wcp_write_le(layout + TXN_LAYOUT_BASE, base, 8);
    will_wcp_write_le(layout + TXN_LAYOUT_PAGE_SIZE, page_size, 4);
    if (txn->layout_bound)
        return !memcmp(txn->layout, layout, sizeof(layout));
    if (will_txn_view(txn)->version ||
        (txn->use_store && txn->local == txn->config.master && txn->store_ready))
        return false;
    if (!txn->store_ready && !txn_load(txn, layout))
        return false;
    for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p)
        if (txn->entries[p].bytes > page_size ||
            (will_txn_peer_pages(txn) && txn->entries[p].owner && txn->entries[p].bytes!=page_size))
            return false;
    if (!will_member_bind_layout(txn->members, layout))
        return false;
    memcpy(txn->layout, layout, sizeof(layout));
    txn->layout_bound = true;
    txn->store_ready = true;
    return true;
}
void will_txn_destroy(will_txn_t *txn) {
    if (!txn)
        return;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (txn->slots[i].txn)
            txn_cancel_links(&txn->slots[i]);
    for (unsigned i = 0; i < TXN_BATCH_CONTEXTS; ++i)
        will_wcp_cancel(txn->net, txn->batch_links[i].ticket);
    for (size_t index = 0; index < sizeof(types) / sizeof(types[0]); ++index)
        will_wcp_register(txn->net, types[index], NULL, NULL);
    will_member_destroy(txn->members);
    if (txn->use_store && txn->store.close)
        txn->store.close(txn->store.ctx);
    free(txn);
}
const will_member_view_t *will_txn_view(const will_txn_t *txn) {
    return txn ? will_member_view(txn->members) : NULL;
}
static bool quiescent(const will_txn_t *txn) {
    if (will_txn_has_pending(txn))
        return false;
    for (unsigned i = 0; i < TXN_BATCH_CONTEXTS; ++i)
        if (txn->batch_links[i].ticket)
            return false;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (txn->slots[i].notify_pending)
            return false;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        for (uint8_t peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer)
            if (txn->slots[i].links[peer].ticket)
                return false;
    return true;
}

bool will_txn_set_policy(will_txn_t *txn, will_member_policy_t policy) {
    return txn && !txn->storage_failed && quiescent(txn) &&
           will_member_set_policy(txn->members, policy);
}

bool will_txn_set_leader(will_txn_t *txn, will_leader_t leader) {
    if (!txn || txn->storage_failed)
        return false;
    const will_member_view_t *view = will_txn_view(txn);
    if (leader.term == view->leader.term)
        return leader.leader_id == view->leader.leader_id;
    if (!quiescent(txn))
        return false;
    if (leader.leader_id == txn->local && txn->local != view->leader.leader_id &&
        (txn->use_store || txn->config.save || !will_txn_view_ready(txn)))
        return false;
    if (!will_member_set_leader(txn->members, leader))
        return false;
    memset(txn->records, 0, sizeof(txn->records));
    memset(txn->slots, 0, sizeof(txn->slots));
    txn->state = WILL_TXN_IDLE;
    txn->config.master = leader.leader_id;
    txn->sequence = txn->snapshot_sequence = 0;
    txn->master_epoch = leader.leader_id == txn->local
                            ? will_wcp_epoch(txn->net)
                            : 0;
    return true;
}

will_node_mask_t will_txn_participants(const will_txn_t *txn) {
    return will_txn_view_ready(txn) ? will_member_participants(txn->members) : 0;
}

will_node_mask_t txn_voters(const will_txn_t *txn) {
    return will_txn_participants(txn);
}

void will_txn_sync_stats(const will_txn_t *txn, will_member_stats_t *out) {
    if (txn)
        will_member_stats(txn->members, out);
}

will_txn_state_t will_txn_state(const will_txn_t *txn) {
    if (!txn)
        return WILL_TXN_IDLE;
    return will_txn_has_pending(txn) ? WILL_TXN_PREPARING : txn->state;
}

will_txn_state_t will_txn_page_state(const will_txn_t *txn, will_page_id_t page) {
    if (!txn || !will_txn_page_valid(page))
        return WILL_TXN_IDLE;
    const txn_slot_t *slot = txn_by_page(txn, page);
    return slot ? slot->record.state : txn->records[page].state;
}

void txn_recover_slots(will_txn_t *txn, uint64_t epoch, uint32_t sequence) {
    bool same_epoch = txn->master_epoch == epoch;
    txn->state = WILL_TXN_IDLE;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        txn_slot_t *slot = &txn->slots[i];
        if (slot->record.state != WILL_TXN_PREPARING)
            continue;
        will_resource_t current = txn->entries[slot->page];
        will_resource_t next = slot->next;
        bool recovered = same_epoch && slot->record.sequence <= sequence &&
            current.owner == next.owner && current.generation == next.generation &&
            current.ownership == next.ownership && current.bytes == next.bytes;
        slot->record.state = recovered ? WILL_TXN_COMMITTED : WILL_TXN_ABORTED;
        txn_finish(slot);
    }
    if (!same_epoch) {
        memset(txn->records, 0, sizeof(txn->records));
        memset(txn->slots, 0, sizeof(txn->slots));
    }
    txn->snapshot_sequence = sequence;
}

/* The physical ticket belongs to this bounded context, never to one slot.
 * Sequence + version protect against callbacks for a recycled transaction. */
static void batch_sent(will_wcp_status_t status, void *ctx) {
    txn_batch_link_t *batch = ctx;
    will_txn_t *txn = batch->txn;
    will_node_mask_t bit = will_member_bit(batch->peer);
    for (unsigned i = 0; i < batch->count; ++i) {
        txn_slot_t *slot = txn_by_sequence(txn, batch->sequences[i]);
        if (!slot || slot->record.version != batch->version)
            continue;
        if (batch->decision)
            slot->batch_decisions &= ~bit;
        else if (status != WILL_WCP_OK && status != WILL_WCP_CANCELLED &&
                 slot->record.state == WILL_TXN_PREPARING && !(slot->votes & bit))
            slot->failed = true;
    }
    if (batch->decision && status != WILL_WCP_OK && status != WILL_WCP_CANCELLED)
        will_member_resync(txn->members, batch->peer);
    *batch = (txn_batch_link_t){0};
}

static will_wcp_status_t enqueue_batch(will_txn_t *txn, txn_slot_t **slots,
    unsigned count, uint8_t peer, will_wcp_type_t type) {
    bool votes = type == WILL_WCP_VOTE_BATCH;
    bool prepares = type == WILL_WCP_PREPARE_BATCH;
    size_t stride = votes ? VOTE_ENTRY : prepares ? PREPARE_ENTRY : DECISION_ENTRY;
    txn_batch_link_t *batch = NULL;
    if (!votes) {
        for (unsigned i = 0; i < TXN_BATCH_CONTEXTS; ++i)
            if (!txn->batch_links[i].ticket) {
                batch = &txn->batch_links[i];
                break;
            }
        if (!batch)
            return WILL_WCP_BUSY;
    }
    uint64_t expires = UINT64_MAX;
    uint8_t data[BATCH_HEADER + WILL_TXN_MAX_IN_FLIGHT * PREPARE_ENTRY] = {0};
    uint32_t version = slots[0]->record.version;
    will_wcp_write_le(data, version, 4);
    data[4] = count;
    if (batch)
        *batch = (txn_batch_link_t){.txn = txn, .version = version,
            .peer = peer, .count = count, .decision = !prepares};
    for (unsigned i = 0; i < count; ++i) {
        txn_slot_t *slot = slots[i];
        uint8_t *entry = data + BATCH_HEADER + i * stride;
        uint64_t deadline = votes || prepares ? slot->deadline : slot->notify_deadline;
        if (deadline < expires)
            expires = deadline;
        will_wcp_write_le(entry, slot->record.sequence, 4);
        if (batch)
            batch->sequences[i] = slot->record.sequence;
        if (prepares) {
            memcpy(entry + 4, slot->prepare_body + 4, PREPARE_ENTRY - 4);
            will_wcp_write_le(entry + 18, slot->deadline - txn->now, 4);
        } else if (!votes) {
            bool committed = slot->record.state == WILL_TXN_COMMITTED;
            entry[4] = committed;
            entry[5] = slot->page;
            if (committed) {
                entry[6] = slot->record.requester;
                will_wcp_write_le(entry + 7, slot->record.request_id, 4);
            }
        }
    }
    const will_wcp_options_t options = {WILL_WCP_P0, true, slots[0]->record.sequence};
    will_wcp_status_t rc = will_wcp_send_prefixed_until(txn->net, peer, type,
        NULL, 0, data, BATCH_HEADER + count * stride, &options, expires,
        batch ? batch_sent : NULL, batch, batch ? &batch->ticket : NULL);
    if (rc != WILL_WCP_OK && batch)
        *batch = (txn_batch_link_t){0};
    if (rc == WILL_WCP_OK) {
        will_node_mask_t bit = will_member_bit(peer);
        for (unsigned i = 0; i < count; ++i) {
            txn_slot_t *slot = slots[i];
            if (votes)
                slot->vote_pending = false;
            else if (prepares)
                slot->prepare_pending &= ~bit;
            else {
                slot->notify_pending &= ~bit;
                slot->batch_decisions |= bit;
            }
        }
    }
    return rc;
}

/* Staging must exist before the source is allowed to copy. Count an
 * actual participant vote (or the leader's local reservation), not an ACK.
 * Gate both the single and batched paths, and leave all other votes free
 * to overlap on the same radio. */
static will_node_mask_t prepare_eligible(const txn_slot_t *slot) {
    will_node_mask_t mask = slot->prepare_pending;
    if (mask && slot->direct && !(slot->votes & will_member_bit(slot->next.owner)))
        mask &= ~will_member_bit(slot->txn->entries[slot->page].owner);
    return mask;
}

/* Only gather independently ready entries of the same view to the same
 * peer, using the same expiry budget. Never wait to fill a container. */
static unsigned gather(will_txn_t *txn, txn_slot_t *first, uint8_t peer,
                        will_wcp_type_t type, txn_slot_t **out) {
    bool votes = type == WILL_WCP_VOTE_BATCH;
    bool prepares = type == WILL_WCP_PREPARE_BATCH;
    will_node_mask_t bit = will_member_bit(peer);
    unsigned count = 1;
    out[0] = first;
    uint64_t expiry = votes || prepares ? first->deadline : first->notify_deadline;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        txn_slot_t *slot = &txn->slots[i];
        if (slot == first || slot->record.version != first->record.version)
            continue;
        uint64_t other = votes || prepares ? slot->deadline : slot->notify_deadline;
        /* A short-lived transaction must not expire another long-lived
         * decision; keep considerably different deadlines separate. */
        uint64_t delta = expiry > other ? expiry - other : other - expiry;
        if (delta > 20 || txn->now >= other)
            continue;
        if (votes ? slot->vote_pending
                  : prepares ? slot->record.state == WILL_TXN_PREPARING &&
                               !slot->failed && (prepare_eligible(slot) & bit)
                             : slot->notify_pending & bit)
            out[count++] = slot;
    }
    return count;
}

enum { FANOUT_BACKOFF_MS = 10 };

static bool fanout_pending(const txn_slot_t *slot) {
    return slot->prepare_pending || slot->notify_pending || slot->vote_pending;
}

/* At most one successful enqueue per slot on each round; rotate the first
 * slot and each peer cursor. On socket backpressure leave the bit pending
 * until a completion/event or the fallback deadline wakes this service. */
static void fanout(will_txn_t *txn, uint64_t now) {
    /* Expiry and view fencing do not depend on transmit admission. Clear
     * obsolete deferred work even during backoff or when another slot is
     * blocked, so a past deadline cannot spin the service task. */
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        txn_slot_t *slot = &txn->slots[i];
        if (slot->vote_pending &&
            (now >= slot->deadline ||
             !will_member_matches(txn->members, txn->config.master, slot->record.version) ||
             !will_member_ready(txn->members)))
            slot->vote_pending = false;
        for (uint8_t peer = 1; peer <= WILL_WCP_MAX_NODES && slot->notify_pending; ++peer) {
            will_node_mask_t bit = will_member_bit(peer);
            if ((slot->notify_pending & bit) &&
                (now >= slot->notify_deadline ||
                 !will_member_matches(txn->members, peer, slot->record.version))) {
                slot->notify_pending &= ~bit;
                will_member_resync(txn->members, peer);
            }
        }
    }
    uint32_t progress = will_wcp_progress(txn->net);
    if (txn->fanout_retry > now && progress == txn->fanout_progress)
        return;
    txn->fanout_progress = progress;
    bool blocked = false;
    for (unsigned n = 0; n < WILL_TXN_MAX_IN_FLIGHT * WILL_WCP_MAX_NODES; ++n) {
        unsigned i = txn->fanout_cursor;
        txn->fanout_cursor = (i + 1) % WILL_TXN_MAX_IN_FLIGHT;
        txn_slot_t *slot = &txn->slots[i];
        if (slot->vote_pending) {
            txn_slot_t *batch[WILL_TXN_MAX_IN_FLIGHT];
            unsigned count = gather(txn, slot, txn->config.master, WILL_WCP_VOTE_BATCH, batch);
            if (count > 1) {
                will_wcp_status_t rc = enqueue_batch(txn, batch, count, txn->config.master, WILL_WCP_VOTE_BATCH);
                if (rc == WILL_WCP_OK)
                    continue;
                if (rc == WILL_WCP_BUSY)
                    break;
            }
            if (now >= slot->deadline ||
                !will_member_matches(txn->members, txn->config.master, slot->record.version) ||
                !will_member_ready(txn->members) ||
                txn_send_vote(slot) != WILL_WCP_BUSY)
                slot->vote_pending = false;
            else
                break;
            continue;
        }
        will_node_mask_t mask = slot->notify_pending ? slot->notify_pending : prepare_eligible(slot);
        for (unsigned p = 0; p < WILL_WCP_MAX_NODES && mask; ++p) {
            uint8_t peer = slot->peer_cursor++ % WILL_WCP_MAX_NODES + 1;
            will_node_mask_t bit = will_member_bit(peer);
            if (!(mask & bit))
                continue;
            bool notify = slot->notify_pending != 0;
            will_wcp_status_t rc;
            if (notify && (now >= slot->notify_deadline ||
                !will_member_matches(txn->members, peer, slot->record.version)))
                rc = WILL_WCP_OFFLINE;
            else if (!notify && slot->failed)
                break;
            else {
                will_wcp_type_t type = notify ? WILL_WCP_DECISION_BATCH : WILL_WCP_PREPARE_BATCH;
                txn_slot_t *batch[WILL_TXN_MAX_IN_FLIGHT];
                unsigned count = gather(txn, slot, peer, type, batch);
                if (count > 1) {
                    rc = enqueue_batch(txn, batch, count, peer, type);
                    if (rc == WILL_WCP_OK)
                        break;
                    if (rc == WILL_WCP_BUSY) {
                        blocked = true;
                        break;
                    }
                }
                rc = notify ? txn_send_notification(slot, peer) : txn_send_prepare(slot, peer);
            }
            if (rc == WILL_WCP_BUSY) {
                blocked = true;
                break;
            }
            if (notify) {
                slot->notify_pending &= ~bit;
                if (rc != WILL_WCP_OK)
                    will_member_resync(txn->members, peer);
            } else {
                slot->prepare_pending &= ~bit;
                if (rc != WILL_WCP_OK)
                    slot->failed = true;
            }
            break;
        }
        if (blocked)
            break; // all these small messages share the same bounded P0 queue
    }
    txn->fanout_retry = now > UINT64_MAX - FANOUT_BACKOFF_MS ? UINT64_MAX : now + FANOUT_BACKOFF_MS;
}

void will_txn_poll(will_txn_t *txn, uint64_t now) {
    if (!txn || now < txn->now || txn->storage_failed)
        return;
    now = will_wcp_service_now_ms(txn->net, now);
    txn->now = now;
    if (!txn->store_ready) {
        if (txn->store_attempted)
            return;
        txn->store_attempted = true;
        txn->store_ready = txn_load(txn, txn->layout);
        if (!txn->store_ready)
            return;
    }
    will_member_poll(txn->members, now);
    const will_member_view_t *view = will_txn_view(txn);
    /* The leader owns the deadline. Replicas keep prepared pages fenced until
     * a decision arrives or a VIEW repairs delivery. */
    if (txn->local != view->leader.leader_id) {
        fanout(txn, now);
        return;
    }
    txn_slot_t *commits[WILL_TXN_MAX_IN_FLIGHT];
    unsigned commit_count = 0;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT && !txn->storage_failed; ++i) {
        txn_slot_t *slot = &txn->slots[i];
        if (slot->record.state != WILL_TXN_PREPARING)
            continue;
        if (slot->failed || now >= slot->deadline ||
            slot->record.version != view->version ||
            (slot->voters & will_txn_participants(txn)) != slot->voters) {
            txn_decide(slot, false);
        } else if (slot->votes == slot->voters) {
            will_wcp_status_t status = slot->staged
                ? txn->participant.progress(txn->participant.ctx,
                                            slot->record.sequence, slot->page)
                : WILL_WCP_OK;
            if (status == WILL_WCP_OK)
                commits[commit_count++] = slot;
            else if (status != WILL_WCP_BUSY)
                txn_decide(slot, false);
        }
    }
    if (!txn->storage_failed)
        txn_decide_batch(commits, commit_count);
    if (!txn->storage_failed)
        fanout(txn, now);
}

bool will_txn_committed(const will_txn_t *txn, uint8_t requester, uint32_t id,
                        will_page_id_t page, uint32_t view) {
    if (!txn || !will_txn_page_valid(page) || txn->storage_failed ||
        will_txn_view(txn)->version != view)
        return false;
    const txn_record_t *record = &txn->records[page];
    return record->state == WILL_TXN_COMMITTED && record->version == view &&
           record->requester == requester && record->request_id == id;
}

uint64_t will_txn_deadline(const will_txn_t *txn) {
    uint64_t deadline = UINT64_MAX;
    if (txn)
        for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
            const txn_slot_t *slot = &txn->slots[i];
            if (slot->record.state == WILL_TXN_PREPARING && slot->deadline < deadline)
                deadline = slot->deadline;
        }
    return deadline;
}

uint64_t will_txn_service_deadline_ms(const will_txn_t *txn) {
    if (!txn || txn->storage_failed)
        return UINT64_MAX;
    if (!txn->store_ready)
        return 0;
    uint64_t due = UINT64_MAX;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        const txn_slot_t *slot = &txn->slots[i];
        if (!fanout_pending(slot))
            continue;
        if (txn->fanout_progress != will_wcp_progress(txn->net))
            return 0;
        uint64_t deadline = slot->notify_pending ? slot->notify_deadline : slot->deadline;
        if (deadline < due)
            due = deadline;
        if (txn->fanout_retry < due)
            due = txn->fanout_retry;
    }
    if (txn->local == will_txn_view(txn)->leader.leader_id &&
        will_txn_has_pending(txn)) {
        for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
            if (txn->slots[i].record.state == WILL_TXN_PREPARING &&
                txn->slots[i].failed)
                return 0;
        /* A leader VIEW needs a stable snapshot, which is deferred while
         * slots prepare. Transport events still drive reachability changes. */
        uint64_t deadline = will_txn_deadline(txn);
        return due < deadline ? due : deadline;
    }
    uint64_t deadline = will_member_deadline(txn->members);
    return due < deadline ? due : deadline;
}

uint64_t will_txn_saves(const will_txn_t *txn) { return txn ? txn->saves : 0; }
