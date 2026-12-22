#include "memory_internal.h"
#include "willos/common/endian.h"
#include "willos/mm/extent.h"
#include "willos/mmu/window.h"
#include <string.h>

typedef struct {
    will_mm_extent_t ram;
    uint32_t generation, ownership;
} object_t;

/* WCP fragments each batch and selectively resends missing fragments. */
enum { SESSION = 12, HEADER = SESSION + 8, BATCH = 4096 };
typedef struct {
    uint32_t sequence, offset, ticket;
    uint8_t page, source, session[SESSION];
    will_resource_t next;
    will_mm_extent_t staging;
    bool authorized, ready, reported, failed;
} move_t;

struct ownership {
    object_t objects[WILL_TXN_RESOURCES];
    move_t move;
    will_mmu_window_t window;
#ifdef CONFIG_WILL_PMA_WINDOW
    uint8_t bounce[BATCH];
#endif
    bool started;
};

bool will_mem_enable_window(will_wdsm_memory_t *m) {
    will_gaddr_t base;
    bool ok =
        m && m->managed && !m->managed->started &&
        will_gaddr_page_base(m->directory, 0, &base) &&
        will_mmu_open(&m->managed->window, base,
                      will_gaddr_page_size(m->directory), WILL_TXN_RESOURCES);
#ifdef CONFIG_WILL_PMA_WINDOW
    if (ok)
        will_fault_start(m);
#endif
    return ok;
}

bool will_mem_faultable(const will_wdsm_memory_t *m) {
    return m && m->managed && m->managed->window.faultable;
}
static void release_extent(struct ownership *o, will_mm_extent_t *e) {
    if (!o->window.storage)
        will_mm_release(e);
    else {
        if (e->data)
            will_mmu_copy(&o->window,
                          (e->data - o->window.storage) / o->window.page_size,
                          0, NULL, o->window.page_size, true);
        *e = (will_mm_extent_t){0};
    }
}

static bool matches(const object_t *obj, uint32_t generation, uint32_t version,
                    uint32_t size) {
    return obj->ram.data && obj->ram.size == size &&
           obj->generation == generation && obj->ownership == version;
}

static bool prepare(void *ctx, uint32_t sequence, uint8_t page,
                    will_resource_t old, will_resource_t next) {
    will_wdsm_memory_t *m = ctx;
    object_t *obj = &m->managed->objects[page];
    move_t *x = &m->managed->move;
    if (x->sequence || next.bytes > will_gaddr_page_size(m->directory))
        return false;
#ifdef CONFIG_WILL_PMA_WINDOW
    if (!next.owner && will_fault_pinned(m, page))
        return false;
#endif
    const will_member_view_t *view = will_txn_view(m->txn);
    uint8_t peer = m->local == old.owner    ? next.owner
                   : m->local == next.owner ? old.owner
                                            : 0;
    if (peer) {
        will_wcp_node_status_t status;
        if (!will_wcp_node_status(m->net, peer, &status) || !status.online ||
            status.epoch != view->epoch[peer])
            return false;
    }
    /* PREPARING fences local accesses before voting. A lost owner may
     * explicitly free its directory entry but cannot supply missing bytes. */
    if (old.owner == m->local && next.owner &&
        !matches(obj, old.generation, old.ownership, old.bytes))
        return false;
    m->managed->started = true;
    will_mmu_window_t *window = &m->managed->window;
    if (old.owner == m->local && obj->ram.data && window->storage) {
        if (!will_mmu_access(window, page, false))
            return false;
        if (!will_mmu_sync(window, page)) {
            /* No vote or transfer yet. */
            if (!will_mmu_access(window, page, true))
                abort();
            return false;
        }
    }
    will_mm_extent_t staging = {0};
    if (next.owner == m->local) {
        if (window->storage) {
            if (obj->ram.data)
                return false;
            uint8_t *data = window->storage + page * window->page_size;
            /* Zeroed at window creation and on every release. */
            if (!old.owner && !will_mmu_sync(window, page))
                return false;
            staging = (will_mm_extent_t){data, next.bytes};
        } else
            staging = will_mm_reserve(next.bytes);
        if (!staging.data)
            return false;
    }
    *x = (move_t){.sequence = sequence,
                  .page = page,
                  .source = old.owner,
                  .next = next,
                  .staging = staging};
    /* A worker-to-worker WCP frame carries both worker epochs. Bind it
     * to the coordinator boot and view as well, since sequences can restart. */
    will_write_le(x->session, view->epoch[m->master], 8);
    will_write_le(x->session + 8, view->version, 4);
    return true;
}

/* Only the committed directory (including a recovery snapshot) may unfreeze
 * a source or publish a destination. Local request timeout is not a decision.
 */
static void finish(void *ctx, will_resource_t entry) {
    will_wdsm_memory_t *m = ctx;
    move_t *x = &m->managed->move;
    object_t *obj = &m->managed->objects[x->page];
    will_wcp_cancel(m->net, x->ticket);
    if (entry.owner != m->local ||
        !matches(obj, entry.generation, entry.ownership, entry.bytes)) {
        release_extent(m->managed, &obj->ram);
        if (entry.owner == m->local && x->staging.data &&
            entry.generation == x->next.generation &&
            entry.ownership == x->next.ownership &&
            entry.bytes == x->staging.size && (!x->source || x->ready)) {
            *obj = (object_t){x->staging, entry.generation, entry.ownership};
            x->staging = (will_mm_extent_t){0};
        }
    }
    release_extent(m->managed, &x->staging);
    if (obj->ram.data && m->managed->window.storage &&
        !will_mmu_access(&m->managed->window, x->page, true)) {
        /* Directory committed. Fail closed, never return ownership locally. */
        release_extent(m->managed, &obj->ram);
    }
    *x = (move_t){0};
}

static uint32_t amount(const move_t *x) {
    uint32_t left = x->next.bytes - x->offset;
    return left < BATCH ? left : BATCH;
}

static uint32_t checksum(const uint8_t *data, uint32_t length) {
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *data++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1)));
    }
    return ~crc;
}

static void delivered(will_wcp_status_t status, void *ctx) {
    move_t *x = ctx;
    x->ticket = 0;
    if (status != WILL_WCP_OK)
        x->failed = true;
}

static void pushed(will_wcp_status_t status, void *ctx) {
    move_t *x = ctx;
    delivered(status, ctx);
    if (status == WILL_WCP_OK)
        x->offset += amount(x);
}

static will_wcp_status_t control(will_wdsm_memory_t *m, uint8_t peer,
                                 will_wcp_type_t type) {
    move_t *x = &m->managed->move;
    const will_wcp_options_t options = {WILL_WCP_P0, true, x->sequence};
    return will_wcp_send(m->net, peer, type, x->session, SESSION, &options,
                         delivered, x, &x->ticket);
}

/* Called only by the coordinator after unanimous PREPARE. A transport ACK
 * never substitutes for the destination's explicit readiness. */
static will_wcp_status_t progress(void *ctx) {
    will_wdsm_memory_t *m = ctx;
    move_t *x = &m->managed->move;
    if (!x->source || !x->next.owner)
        return WILL_WCP_OK;
    if (x->failed)
        return WILL_WCP_REJECTED;
    if (!x->authorized) {
        if (x->source != m->local) {
            will_wcp_status_t status =
                control(m, x->source, WILL_WCP_MOVE_TRANSFER);
            if (status != WILL_WCP_OK)
                return status;
        }
        x->authorized = true;
    }
    return x->ready ? WILL_WCP_OK : WILL_WCP_BUSY;
}

static bool pending(will_wdsm_memory_t *m, move_t *x) {
    will_resource_t current;
    uint8_t target;
    return x->sequence && x->source && x->next.owner &&
           will_txn_pending(m->txn, x->page, &current, &target) &&
           target == x->next.owner && current.owner == x->source;
}

static bool connected(will_wdsm_memory_t *m, uint8_t peer) {
    will_wcp_node_status_t status;
    return will_wcp_node_status(m->net, peer, &status) && status.online &&
           status.epoch == will_txn_view(m->txn)->epoch[peer];
}

void ownership_poll(will_wdsm_memory_t *m) {
#ifdef CONFIG_WILL_PMA_WINDOW
    will_fault_poll(m);
#endif
    move_t *x = &m->managed->move;
    if (x->ticket || x->failed || !pending(m, x))
        return;
    if (m->local == x->next.owner && m->local != m->master && x->ready &&
        !x->reported) {
        will_wcp_status_t status = control(m, m->master, WILL_WCP_MOVE_READY);
        x->reported = status == WILL_WCP_OK;
        x->failed = !x->reported && status != WILL_WCP_BUSY;
        return;
    }
    if (m->local != x->source || !x->authorized || !amount(x) ||
        !connected(m, x->next.owner))
        return;
    uint32_t n = amount(x);
    uint8_t frame[HEADER];
    const uint8_t *data = m->managed->objects[x->page].ram.data + x->offset;
#ifdef CONFIG_WILL_PMA_WINDOW
    if (m->managed->window.storage) {
        will_mmu_copy(&m->managed->window, x->page, x->offset,
                      m->managed->bounce, n, false);
        data = m->managed->bounce;
    }
#endif
    memcpy(frame, x->session, SESSION);
    will_write_le(frame + SESSION, x->offset, 4);
    will_write_le(frame + SESSION + 4, checksum(data, n), 4);
    const will_wcp_options_t options = {WILL_WCP_P1, true, x->sequence};
    will_wcp_status_t status = will_wcp_send_prefixed(
        m->net, x->next.owner, WILL_WCP_MOVE_DATA, frame, HEADER, data, n,
        &options, pushed, x, &x->ticket);
    x->failed = status != WILL_WCP_OK && status != WILL_WCP_BUSY;
}

static bool receive(will_wcp_t *net, const will_wcp_message_t *msg, void *ctx) {
    (void)net;
    will_wdsm_memory_t *m = ctx;
    move_t *x = &m->managed->move;
    if (!pending(m, x) || msg->transaction != x->sequence ||
        !connected(m, msg->peer) || msg->length < SESSION ||
        memcmp(msg->data, x->session, SESSION))
        return false;
    if (msg->type == WILL_WCP_MOVE_TRANSFER) {
        if (msg->length != SESSION || msg->peer != m->master ||
            m->local != x->source)
            return false;
        x->authorized = true;
        return true;
    }
    if (msg->type == WILL_WCP_MOVE_READY) {
        if (msg->length != SESSION || m->local != m->master ||
            msg->peer != x->next.owner || !x->authorized)
            return false;
        x->ready = true;
        return true;
    }
    uint32_t n = amount(x);
    if (msg->type != WILL_WCP_MOVE_DATA || msg->peer != x->source ||
        m->local != x->next.owner || !n || msg->length != HEADER + n ||
        will_read_le(msg->data + SESSION, 4) != x->offset ||
        checksum(msg->data + HEADER, n) !=
            will_read_le(msg->data + SESSION + 4, 4))
        return false;
    if (m->managed->window.storage)
        will_mmu_copy(&m->managed->window, x->page, x->offset,
                      (void *)(msg->data + HEADER), n, true);
    else
        memcpy(x->staging.data + x->offset, msg->data + HEADER, n);
    x->offset += n;
    if (x->offset == x->next.bytes) {
        if (m->managed->window.storage &&
            !will_mmu_sync(&m->managed->window, x->page))
            return false;
        x->ready = true;
    }
    return true;
}

static const will_wcp_type_t types[] = {
    WILL_WCP_MOVE_TRANSFER, WILL_WCP_MOVE_DATA, WILL_WCP_MOVE_READY};
bool ownership_start(will_wdsm_memory_t *m) {
    m->managed = calloc(1, sizeof(*m->managed));
    if (!m->managed)
        return false;
    const will_txn_participant_t hooks = {m, prepare, progress, finish};
    if (!will_txn_participant(m->txn, &hooks))
        goto fail;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (!will_wcp_register(m->net, types[i], receive, m)) {
            while (i)
                will_wcp_register(m->net, types[--i], NULL, NULL);
            will_txn_participant(m->txn, NULL);
            goto fail;
        }
    }
    return true;
fail:
    free(m->managed);
    m->managed = NULL;
    return false;
}

void ownership_stop(will_wdsm_memory_t *m) {
#ifdef CONFIG_WILL_PMA_WINDOW
    will_fault_stop(m);
#endif
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        will_wcp_register(m->net, types[i], NULL, NULL);
    will_txn_participant(m->txn, NULL);
    will_wcp_cancel(m->net, m->managed->move.ticket);
    release_extent(m->managed, &m->managed->move.staging);
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; i++)
        release_extent(m->managed, &m->managed->objects[i].ram);
    will_mmu_close(&m->managed->window);
    free(m->managed);
    m->managed = NULL;
}

will_status_t will_mem_alloc(will_wdsm_memory_t *m, uint32_t size,
                             will_mem_ref_t *out, uint16_t timeout,
                             will_gaddr_done_t done, void *ctx) {
    if (!m || !m->managed || !size || !out || !timeout || !done ||
        size > will_gaddr_page_size(m->directory))
        return WILL_ERR_INVALID;
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; i++) {
        will_page_entry_t entry;
        will_status_t status = will_gaddr_query(m->directory, i, &entry);
        if (status != WILL_OK)
            return status;
        if (entry.state != WILL_PAGE_FREE || entry.generation == UINT32_MAX)
            continue;
        will_gaddr_t base;
        if (!will_gaddr_page_base(m->directory, i, &base))
            return WILL_ERR_INVALID;
        status = will_gaddr_change(m->directory, i, WILL_ADDR_ALLOC, size,
                                   &entry, timeout, done, ctx);
        if (status == WILL_OK)
            *out = (will_mem_ref_t){base, entry.generation + 1};
        return status;
    }
    return WILL_ERR_NO_SPACE;
}

static will_status_t lookup(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            will_page_id_t *page, will_page_entry_t *entry) {
    uint32_t offset;
    if (!m || !m->managed ||
        !will_gaddr_locate(m->directory, ref.address, page, &offset) || offset)
        return WILL_ERR_INVALID;
    will_status_t status = will_gaddr_query(m->directory, *page, entry);
    if (status != WILL_OK)
        return status;
    if (entry->state == WILL_PAGE_RESERVED ||
        entry->state == WILL_PAGE_MIGRATING ||
        entry->state == WILL_PAGE_RECLAIMING)
        return WILL_ERR_BUSY;
    if (entry->generation != ref.generation || !entry->bytes)
        return WILL_ERR_STALE;
    return WILL_OK;
}

static will_status_t local(will_wdsm_memory_t *m, will_page_id_t page,
                           const will_page_entry_t *entry) {
    if (entry->owner != m->local)
        return WILL_ERR_REJECTED;
    return matches(&m->managed->objects[page], entry->generation,
                   entry->ownership, entry->bytes)
               ? WILL_OK
               : WILL_ERR_NOT_FOUND;
}

will_status_t will_mem_acquire(will_wdsm_memory_t *m, will_mem_ref_t ref,
                               uint16_t timeout, will_gaddr_done_t done,
                               void *ctx) {
    if (!timeout || !done)
        return WILL_ERR_INVALID;
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t status = lookup(m, ref, &page, &entry);
    if (status != WILL_OK)
        return status;
    if (entry.owner == m->local) {
        status = local(m, page, &entry);
        if (status == WILL_OK)
            done(WILL_OK, page, ctx);
        return status;
    }
    return will_gaddr_change(m->directory, page, WILL_ADDR_MOVE, entry.bytes,
                             &entry, timeout, done, ctx);
}

will_status_t will_mem_free(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            uint16_t timeout, will_gaddr_done_t done,
                            void *ctx) {
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t status = lookup(m, ref, &page, &entry);
    if (status != WILL_OK)
        return status;
    return will_gaddr_change(m->directory, page, WILL_ADDR_FREE, entry.bytes,
                             &entry, timeout, done, ctx);
}

static will_status_t access_bytes(will_wdsm_memory_t *m, will_mem_ref_t ref,
                                  uint32_t offset, void *out, const void *in,
                                  uint32_t size) {
    will_page_id_t page;
    will_page_entry_t entry;
    if (!out && !in)
        return WILL_ERR_INVALID;
    will_status_t status = lookup(m, ref, &page, &entry);
    if (status != WILL_OK)
        return status;
    status = local(m, page, &entry);
    if (status != WILL_OK)
        return status;
    if (!will_range_valid((will_range_t){offset, size}, entry.bytes))
        return WILL_ERR_INVALID;
    uint8_t *data = m->managed->objects[page].ram.data + offset;
    if (in)
        memcpy(data, in, size);
    else
        memcpy(out, data, size);
    return WILL_OK;
}

will_status_t will_mem_read(will_wdsm_memory_t *m, will_mem_ref_t ref,
                            uint32_t offset, void *out, uint32_t size) {
    return access_bytes(m, ref, offset, out, NULL, size);
}
will_status_t will_mem_write(will_wdsm_memory_t *m, will_mem_ref_t ref,
                             uint32_t offset, const void *in, uint32_t size) {
    return access_bytes(m, ref, offset, NULL, in, size);
}

typedef struct {
    will_wdsm_memory_t *memory;
    will_mem_ref_t ref;
    will_mem_visit_t visit;
    will_gaddr_done_t resume;
    void *ctx;
} access_t;

static void *application_ptr(struct ownership *o, will_page_id_t page) {
    return o->window.application
               ? o->window.application + page * o->window.page_size
               : o->objects[page].ram.data;
}

static void acquired(will_status_t status, will_page_id_t page, void *ctx) {
    access_t op = *(access_t *)ctx;
    free(ctx);
    void *ptr = NULL;
    uint32_t bytes = 0;
    if (status == WILL_OK) {
        will_page_entry_t entry;
        status = lookup(op.memory, op.ref, &page, &entry);
        if (status == WILL_OK)
            status = local(op.memory, page, &entry);
        if (status == WILL_OK) {
            ptr = application_ptr(op.memory->managed, page);
            bytes = entry.bytes;
        }
    }
    if (op.resume)
        op.resume(status, page, op.ctx);
    else
        op.visit(status, ptr, bytes, op.ctx);
}

static will_status_t access_request(will_wdsm_memory_t *m, will_mem_ref_t ref,
                                    uint16_t timeout, will_mem_visit_t visit,
                                    will_gaddr_done_t resume, void *ctx,
                                    uint32_t offset) {
    /* Local hits require neither a transaction nor a heap allocation. */
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t result = lookup(m, ref, &page, &entry);
    if (result != WILL_OK)
        return result;
    if (offset >= entry.bytes)
        return WILL_ERR_INVALID;
    if (entry.owner == m->local) {
        result = local(m, page, &entry);
        if (result != WILL_OK)
            return result;
        if (resume)
            resume(WILL_OK, page, ctx);
        else
            visit(WILL_OK, application_ptr(m->managed, page), entry.bytes, ctx);
        return WILL_OK;
    }
    access_t *op = malloc(sizeof(*op));
    if (!op)
        return WILL_ERR_NO_SPACE;
    *op = (access_t){m, ref, visit, resume, ctx};
    will_status_t status =
        will_gaddr_change(m->directory, page, WILL_ADDR_MOVE, entry.bytes,
                          &entry, timeout, acquired, op);
    if (status != WILL_OK)
        free(op);
    return status;
}

will_status_t will_vmem_access(will_wdsm_memory_t *m, will_mem_ref_t ref,
                               uint16_t timeout, will_mem_visit_t visit,
                               void *ctx) {
    if (!m || !visit || !timeout)
        return WILL_ERR_INVALID;
    return access_request(m, ref, timeout, visit, NULL, ctx, 0);
}

will_status_t will_vmem_resolve(will_wdsm_memory_t *m, will_mem_ref_t ref,
                                uintptr_t fault, uint16_t timeout,
                                will_gaddr_done_t done, void *ctx) {
    if (!m || !timeout || !done)
        return WILL_ERR_INVALID;
    if (!will_mem_faultable(m))
        return WILL_ERR_UNSUPPORTED;
    will_page_id_t page;
    uint32_t offset;
    if (!will_gaddr_locate(m->directory, fault, &page, &offset) ||
        fault - offset != ref.address)
        return WILL_ERR_INVALID;
    return access_request(m, ref, timeout, NULL, done, ctx, offset);
}
