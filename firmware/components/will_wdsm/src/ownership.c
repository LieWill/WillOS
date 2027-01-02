#include "willos/short_trace.h"
#include "memory_internal.h"
#include "peer_pages.h"
#include "span.h"
#include "sparse_page.h"
#include "willos/common/endian.h"
#include "willos/mm/extent.h"
#include "willos/mm/page_pool.h"
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
#include "willos/mm/pair_guard.h"
#endif
#include "willos/mmu/window.h"
#include "willos/mmu/buddy.h"
#include <string.h>
#include <stdatomic.h>
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "willos/net/wcp_espnow.h"
typedef TaskHandle_t worker_id_t;
#else
#include <pthread.h>
typedef pthread_t worker_id_t;
#endif
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#endif

enum page_state { EMPTY, VALID, FROZEN, SCRUBBING, POISONED };
typedef struct {
    will_mm_extent_t ram;
    enum page_state state;
    uint32_t scrub;
    uint32_t generation, ownership;
} object_t;

/* WCP fragments each batch and selectively resends missing fragments. */
enum { SESSION = 12, HEADER = SESSION + 8, BATCH = 4096, FETCH_SLOTS = 3,
       SCRUB_SLICE = 16384, SCRUB_INTERVAL_MS = 8 };
typedef struct {
    will_wdsm_memory_t *memory;
    uint32_t sequence, offset, ticket;
    uint8_t page, source, session[SESSION];
    will_resource_t next;
    will_mm_extent_t staging;
    bool authorized, ready, reported, told, direct;
    uint8_t failed, backoff;
    uint32_t batch;
    uint64_t start, deadline, retry;
} move_t;

enum { FETCH_HEADER = 35, FETCH_REPLY_TTL_MS = 2000,
       FETCH_RETRY_MS = 8, FETCH_BATCH_ENTRY = 4 + FETCH_HEADER };
typedef struct {
    will_wdsm_memory_t *memory;
    uint8_t header[FETCH_HEADER], peer;
    uint32_t ticket, id;
    uint64_t deadline, retry;
    bool submitted, peer_wait;
    will_mem_ref_t peer_ref;
    uint32_t peer_offset, peer_length;
    void *out, *ctx;
    will_wdsm_done_t done;
    will_status_t error;
    span_plan_t plan;
} fetch_t;

typedef struct {
    uint64_t epoch, deadline, retry;
    uint32_t id;
    uint8_t header[FETCH_HEADER];
} fetch_reply_t;

typedef struct {
    will_wdsm_memory_t *memory;
    uint32_t ticket, ids[FETCH_SLOTS];
    uint64_t epoch;
    uint8_t peer;
} fetch_batch_t;

struct ownership {
    fetch_t fetches[FETCH_SLOTS];
    fetch_batch_t batch;
    /* One caller can occupy only its own three descriptors. No payload is
     * copied until the shared WCP transport has reserved space for it. */
    fetch_reply_t replies[WILL_WCP_MAX_NODES][FETCH_SLOTS];
    unsigned fetch_cursor, reply_cursor;
    bool prefer_fetch, sparse_send;
    uint32_t fetch_id, transport_progress;
    worker_id_t service;
#ifdef ESP_PLATFORM
    StaticSemaphore_t pin_storage;
    SemaphoreHandle_t pin_signal;
#else
    pthread_mutex_t pin_lock;
    pthread_cond_t pin_signal;
#endif
    void (*wake)(void *);
    void *wake_ctx;
    atomic_uint pin_phase;
    will_mem_ref_t pin_ref;
    uint16_t pin_timeout;
    will_status_t pin_result;
    uint16_t scrub_cursor;
    uint8_t move_cursor;
    bool pinned;
    uint8_t pin_page;
    /* At most two directory calls. Transfer the page, never a call pointer,
     * into the transaction only while processing its matching envelope. */
    struct { uint8_t page; uint8_t *data; } offered[2];
    uint32_t accepting;
    object_t objects[WILL_TXN_RESOURCES];
    move_t moves[WILL_TXN_MAX_IN_FLIGHT];
    will_mmu_window_t window;
    will_page_pool_t pool;
    bool pooled;
    will_wdsm_stats_t stats;
    unsigned trace_next, trace_count;
    will_wdsm_trace_t *trace;
    uint64_t last_poll, scrub_due;
    uint16_t scrub_depth;
    bool started, stopping;
};

#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
bool ownership_pinned(const will_wdsm_memory_t *m, unsigned page) {
    return m->managed && m->managed->pinned && m->managed->pin_page == page;
}
#endif

bool will_mem_enable_window(will_wdsm_memory_t *m) {
    will_gaddr_t base;
    bool ok = m && m->managed && !m->peer && !m->managed->started &&
              will_gaddr_page_base(m->directory, 0, &base) &&
              will_mmu_open(&m->managed->window, base, will_gaddr_page_size(m->directory),
                            WILL_TXN_RESOURCES);
    if (ok && m->managed->pooled) {
        will_page_pool_close(&m->managed->pool);
        m->managed->pooled = false;
    }
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (ok)
        will_fault_start(m);
#endif
    return ok;
}

bool will_mem_enable_peer_guarded(will_wdsm_memory_t *m) {
    if(!m || !m->peer || !m->managed || m->managed->started || !m->managed->pooled)
        return false;
    if(will_page_pool_guarded_range(&m->managed->pool)){
#if defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES) && !defined(CONFIG_WILL_TEST_DUAL_GUARD)
        if(!will_txn_transparent_peer_pages(m->txn))return false;
#endif
        /* Every logical base must equal its reserved application VA; never
         * enter guarded scope with a different address convention. */
        for(unsigned p=0;p<WILL_POOL_PAGES;++p){
            will_gaddr_t a;
            if(!will_gaddr_page_base(m->directory,p,&a) || (will_gaddr_t)(uintptr_t)a!=a ||
               will_page_pool_guard_address(&m->managed->pool,p)!=(void *)(uintptr_t)a)
                return false;
        }
    }
    bool ok=will_page_pool_enable_guarded(&m->managed->pool);
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(ok) will_fault_start(m);
#endif
    return ok;
}
void *will_mem_peer_guarded_pointer(const will_wdsm_memory_t *m, will_mem_ref_t ref) {
    will_page_id_t page;
    uint32_t offset;
    if (!m || !m->peer || !m->managed || !ref.generation ||
        !will_gaddr_locate(m->directory,ref.address,&page,&offset) || offset)
        return NULL;
    /* An address is not a grant. The fault service validates the live ref. */
    return will_page_pool_guard_address(&m->managed->pool,page);
}
static bool range_guarded(const will_wdsm_memory_t *m){
    return m && m->managed && will_page_pool_guarded_range(&m->managed->pool);
}
static bool fixture_page(const will_wdsm_memory_t *m,unsigned page){
    return m && m->managed && will_page_pool_fixture_page(&m->managed->pool,page);
}
static bool fixture_ref(const will_wdsm_memory_t *m,will_mem_ref_t ref){
    will_page_id_t page;uint32_t off;
    return m && m->managed && will_gaddr_locate(m->directory,ref.address,&page,&off) &&
           fixture_page(m,page);
}
bool will_mem_faultable(const will_wdsm_memory_t *m) {
    return m && m->managed && (m->managed->window.faultable ||
                               will_page_pool_guarded(&m->managed->pool));
}
void will_wdsm_set_wake(will_wdsm_memory_t *m, void (*wake)(void *), void *ctx) {
    if (m) {
        m->managed->wake = wake;
        m->managed->wake_ctx = ctx;
    }
}

void ownership_wake(will_wdsm_memory_t *m) {
    if (m->managed->wake)
        m->managed->wake(m->managed->wake_ctx);
#ifdef ESP_PLATFORM
    else
        will_wcp_espnow_wake();
#endif
}

static move_t *move_by_page(struct ownership *o, uint8_t page) {
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (o->moves[i].sequence && o->moves[i].page == page)
            return &o->moves[i];
    return NULL;
}

static move_t *move_slot(struct ownership *o, uint8_t page) {
    if (move_by_page(o, page))
        return NULL;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (!o->moves[i].sequence)
            return &o->moves[i];
    return NULL;
}

static move_t *move_by_sequence(struct ownership *o, uint32_t sequence) {
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (o->moves[i].sequence == sequence)
            return &o->moves[i];
    return NULL;
}

static void fetch_finish(will_wdsm_memory_t *m, fetch_t *slot, will_status_t status) {
    fetch_t op = *slot;
    will_wcp_cancel(m->net, op.ticket);
    *slot = (fetch_t){0};
    fetch_batch_t *batch = &m->managed->batch;
    if (batch->ticket) {
        bool live = false;
        for (unsigned i = 0; i < FETCH_SLOTS; ++i)
            if (batch->ids[i] && m->managed->fetches[i].done &&
                m->managed->fetches[i].id == batch->ids[i])
                live = true;
        if (!live)
            will_wcp_cancel(m->net, batch->ticket);
    }
    op.done(status, op.ctx);
}

static void release_extent(struct ownership *o, unsigned page_id, will_mm_extent_t *e) {
    if (!e->data)
        return;
    if (o->pooled) {
        will_page_pool_release(&o->pool, page_id, e->data);
        o->stats.scrubbed_bytes += WILL_POOL_PAGE_BYTES;
        *e = (will_mm_extent_t){0};
        return;
    }
    if (!o->window.storage) {
        will_mm_release(e);
        return;
    }
    size_t page = (e->data - o->window.storage) / o->window.page_size;
    object_t *obj = &o->objects[page];
#ifdef CONFIG_WILL_PMA_BUDDY
    if (!will_mmu_access(&o->window,page,false)) abort();
#endif
    if (obj->state != SCRUBBING)
        ++o->scrub_depth;
    obj->state = SCRUBBING;
    obj->scrub = 0;
    *e = (will_mm_extent_t){0};
}

static void scrub_step(struct ownership *s) {
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; ++i) {
        unsigned page = s->scrub_cursor++ % WILL_TXN_RESOURCES;
        object_t *obj = &s->objects[page];
        if (obj->state != SCRUBBING)
            continue;
        size_t n = s->window.page_size - obj->scrub;
        if (n > SCRUB_SLICE)
            n = SCRUB_SLICE;
        if (!will_mmu_copy(&s->window, page, obj->scrub, NULL, n, true)) {
            obj->state = POISONED;
            --s->scrub_depth;
            return;
        }
        obj->scrub += n;
        s->stats.scrubbed_bytes += n;
        if (obj->scrub == s->window.page_size) {
            obj->state = will_mmu_sync(&s->window, page) ? EMPTY : POISONED;
#ifdef CONFIG_WILL_PMA_BUDDY
            if (obj->state == EMPTY) will_frame_release(&s->window,page);
#endif
            --s->scrub_depth;
        }
        return;
    }
}

static bool matches(const object_t *obj, uint32_t generation, uint32_t version, uint32_t size) {
    return (obj->state == VALID || obj->state == FROZEN) && obj->ram.data &&
           obj->ram.size == size && obj->generation == generation && obj->ownership == version;
}

/* Owner-task only: never print or allocate from the transfer path. */
static void trace_event(will_wdsm_memory_t *m, uint32_t sequence, uint8_t page, unsigned event) {
    struct ownership *state = m->managed;
    if (!state->trace)
        return;
    will_wdsm_trace_t *record = NULL;
    if (event == WILL_WDSM_TRACE_PREPARE) {
        record = &state->trace[state->trace_next];
        state->trace_next = (state->trace_next + 1) % WILL_WDSM_TRACE_CAPACITY;
        if (state->trace_count < WILL_WDSM_TRACE_CAPACITY)
            ++state->trace_count;
        *record = (will_wdsm_trace_t){.sequence = sequence, .page = page};
    } else {
        for (unsigned i = 0; i < state->trace_count; ++i) {
            unsigned n = (state->trace_next + WILL_WDSM_TRACE_CAPACITY - 1 - i) % WILL_WDSM_TRACE_CAPACITY;
            if (state->trace[n].sequence == sequence && state->trace[n].page == page) {
                record = &state->trace[n];
                break;
            }
        }
    }
    if (record && !(record->valid & (1u << event))) {
        record->at_ms[event] = memory_now(m);
        record->valid |= 1u << event;
    }
}

void will_wdsm_trace_enable(will_wdsm_memory_t *m, bool enabled) {
    if (m && m->managed) {
        if (!enabled) {
            free(m->managed->trace);
            m->managed->trace = NULL;
        } else if (!m->managed->trace)
            m->managed->trace = calloc(WILL_WDSM_TRACE_CAPACITY, sizeof(*m->managed->trace));
        m->managed->trace_next = m->managed->trace_count = 0;
    }
}

size_t will_wdsm_trace_read(const will_wdsm_memory_t *m, will_wdsm_trace_t *out, size_t capacity) {
    if (!m || !m->managed || !out)
        return 0;
    const struct ownership *state = m->managed;
    size_t count = state->trace_count < capacity ? state->trace_count : capacity;
    for (size_t i = 0; i < count; ++i) {
        unsigned n = (state->trace_next + WILL_WDSM_TRACE_CAPACITY - count + i) % WILL_WDSM_TRACE_CAPACITY;
        out[i] = state->trace[n];
    }
    return count;
}

static bool offer_page(void *ctx, uint8_t page) {
    struct ownership *s = ctx;
    if (!s->pooled || s->stopping || move_by_page(s, page))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if (!s->offered[i].data) {
            s->offered[i].page = page;
            s->offered[i].data = will_page_pool_reserve(&s->pool, page);
            return s->offered[i].data != NULL;
        }
    return false;
}

static uint8_t *take_offer(struct ownership *s, uint8_t page) {
    for (unsigned i = 0; i < 2; ++i)
        if (s->offered[i].data && s->offered[i].page == page) {
            uint8_t *data = s->offered[i].data;
            s->offered[i].data = NULL;
            return data;
        }
    return NULL;
}

static void discard_page(void *ctx, uint8_t page) {
    struct ownership *s = ctx;
    uint8_t *data = take_offer(s, page);
    if (data)
        will_page_pool_release(&s->pool, page, data);
}

static bool p_locked(const will_wdsm_memory_t *m,unsigned pg) {
    return m->peer && ((m->peer->locks[pg/32]|m->peer->quarantine[pg/32]) & (UINT32_C(1)<<(pg%32)));
}
static peer_retire_t *p_retiring(const will_wdsm_memory_t *m,unsigned pg) {
    if (m->peer) for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (m->peer->retires[i].key.id && m->peer->retires[i].key.page==pg)
            return &m->peer->retires[i];
    return NULL;
}
static bool prepare(void *ctx, uint32_t sequence, uint8_t page, will_resource_t old,
                    will_resource_t next) {
    will_wdsm_memory_t *m = ctx;
    if(fixture_page(m,page)&&!range_guarded(m)&&(old.owner||next.owner!=memory_leader(m)||next.bytes!=WILL_POOL_PAGE_BYTES))
        return false; /* one trusted allocation only: no legacy owner move/free */
    object_t *obj = &m->managed->objects[page];
    if (m->peer && (old.bytes || next.bytes)) {
        /* Transactions create/retire the allocation anchor only. A stale
         * journal cannot manufacture, steal, or unfreeze a peer-owned page. */
        if (old.owner && next.owner) return false;
        if (p_locked(m,page) || (!old.owner && obj->ram.data)) return false;
        peer_retire_t *ret=p_retiring(m,page);
        if (old.owner && !next.owner) {
            /* Requester must have frozen the current token. Any other copy vetoes. */
            uint8_t requester=will_txn_preparing_requester(m->txn,sequence,page);
            if (!requester || requester>WILL_WCP_MAX_NODES) return false;
            if (requester==m->local) {
                if (!ret || ret->key.gen!=old.generation || ret->key.source!=m->local ||
                    ret->key.source_epoch!=will_wcp_epoch(m->net) || obj->state!=FROZEN ||
                    !matches(obj,old.generation,ret->key.serial,old.bytes)) return false;
            } else if (ret || obj->ram.data) return false;
        }
        for (unsigned i=0;i<PEER_SLOTS;++i)
            if (m->peer->waits[i].key.id && m->peer->waits[i].key.page==page &&
                m->peer->waits[i].sent) return false;
    }
    move_t *x = move_slot(m->managed, page);
    if ((m->managed->pinned && m->managed->pin_page == page) || !x ||
        next.bytes > will_gaddr_page_size(m->directory))
        return false;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (!next.owner && will_fault_pinned(m, page))
        return false;
#endif
    const will_member_view_t *view = will_txn_view(m->txn);
    uint8_t peer = m->local == old.owner ? next.owner : m->local == next.owner ? old.owner : 0;
    if ((obj->state == SCRUBBING || obj->state == POISONED) && next.owner == m->local)
        return false;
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
    will_mmu_window_t *window = &m->managed->window;
    if (old.owner == m->local && obj->ram.data && obj->state != POISONED && window->storage) {
        if (!will_mmu_access(window, page, false)) {
            obj->state = POISONED;
            return false;
        }
        if (!will_mmu_sync(window, page)) {
            /* No vote or transfer yet. */
            if (!will_mmu_access(window, page, true))
                obj->state = POISONED;
            return false;
        }
    }
    will_mm_extent_t staging = {0};
    if (next.owner == m->local) {
        if (window->storage) {
            if (obj->ram.data)
                return false;
#ifdef CONFIG_WILL_PMA_BUDDY
            if (!will_frame_bind(window,page)) return false;
#endif
            uint8_t *data = window->storage + page * window->page_size;
            /* Zeroed at window creation and on every release. */
            if (!old.owner && !will_mmu_sync(window, page)) {
#ifdef CONFIG_WILL_PMA_BUDDY
                will_frame_release(window,page);
#endif
                return false;
            }
            staging = (will_mm_extent_t){data, next.bytes};
        } else if (m->managed->pooled) {
            uint8_t *data = m->managed->accepting == sequence
                ? take_offer(m->managed, page)
                : will_page_pool_reserve(&m->managed->pool, page);
            staging = (will_mm_extent_t){data, data ? next.bytes : 0};
        } else
            staging = will_mm_reserve(next.bytes);
        if (!staging.data)
            return false;
    }
    if (old.owner == m->local && obj->state == VALID) {
        if (m->managed->pooled) will_page_pool_freeze(&m->managed->pool, page);
        obj->state = FROZEN;
    }
    m->managed->started = true;
    *x = (move_t){.memory = m,
                  .start = memory_now(m),
                  .deadline = will_txn_page_deadline(m->txn, page),
                  .sequence = sequence,
                  .page = page,
                  .source = old.owner,
                  .next = next,
                  .staging = staging};
    /* A flagged source PREPARE is sent only after staging at the new owner.
     * It grants a copy to that owner, never a change of write authority. */
    x->direct = will_txn_direct_move(m->txn, sequence, page);
    x->authorized = x->direct;
    trace_event(m, sequence, page, WILL_WDSM_TRACE_PREPARE);
    if (x->authorized)
        trace_event(m, sequence, page, WILL_WDSM_TRACE_AUTH);
    /* A worker-to-worker WCP frame carries both worker epochs. Bind it
     * to the coordinator boot and view as well, since sequences can restart. */
    will_write_le(x->session, view->epoch[memory_leader(m)], 8);
    will_write_le(x->session + 8, view->version, 4);
    return true;
}

/* Only the committed directory (including a recovery snapshot) may unfreeze
 * a source or publish a destination. Local request timeout is not a decision.
 */
static void finish(void *ctx, uint32_t sequence, uint8_t page, will_resource_t entry) {
    will_wdsm_memory_t *m = ctx;
    move_t *x = move_by_page(m->managed, page);
    if (!x || x->sequence != sequence)
        return;
    object_t *obj = &m->managed->objects[x->page];
    if (x->source && x->next.owner && x->source == m->local) {
        will_wdsm_stats_t *s = &m->managed->stats;
        uint64_t elapsed = memory_now(m) - x->start;
        if (elapsed > s->max_migration_ms)
            s->max_migration_ms = elapsed;
        if (entry.owner == x->next.owner && entry.ownership == x->next.ownership)
            ++s->migration_count;
        else
            ++s->migration_failed;
    }
    trace_event(m, sequence, page, WILL_WDSM_TRACE_FINISH);
    will_wcp_cancel(m->net, x->ticket);
    peer_retire_t *ret=p_retiring(m,page);
    if (ret && ret->key.source==m->local && !x->next.owner &&
        entry.owner && entry.generation==ret->key.gen) {
        /* Failed FREE cannot release the source's fenced bytes. Retry the
         * explicit retirement, never thaw on an ambiguous result. */
        *x=(move_t){0}; ownership_wake(m); return;
    }
    bool keep_returned = m->peer && !x->next.owner && entry.owner==m->local &&
        obj->ram.data && obj->generation==entry.generation && obj->ram.size==entry.bytes &&
        obj->ownership>=entry.ownership;
    if (entry.owner != m->local ||
        (!keep_returned && !matches(obj, entry.generation, entry.ownership, entry.bytes))) {
        release_extent(m->managed, page, &obj->ram);
        if (entry.owner == m->local && x->staging.data &&
            entry.generation == x->next.generation && entry.ownership == x->next.ownership &&
            entry.bytes == x->staging.size && (!x->source || x->ready)) {
            *obj = (object_t){.ram = x->staging,
                              .state = VALID,
                              .generation = entry.generation,
                              .ownership = entry.ownership};
            x->staging = (will_mm_extent_t){0};
        }
    }
    release_extent(m->managed, x->page, &x->staging);
    if (obj->state == FROZEN)
        obj->state = obj->ram.data ? VALID : EMPTY;
    if (m->managed->pooled && obj->ram.data && obj->state == VALID)
        will_page_pool_publish(&m->managed->pool, page);
    if (obj->ram.data && obj->state == VALID && m->managed->window.storage &&
        !will_mmu_access(&m->managed->window, x->page, true)) {
        obj->state = POISONED;
    }
#ifdef ESP_PLATFORM
    if (entry.owner == m->local &&
        !matches(obj, entry.generation, entry.ownership, entry.bytes))
        ESP_LOGE("wdsm", "unpublished page=%u seq=%lu gen=%lu owner_ver=%lu ready=%d state=%d",
                 x->page, (unsigned long)x->sequence, (unsigned long)entry.generation,
                 (unsigned long)entry.ownership, x->ready, obj->state);
#endif
    if (m->peer && entry.generation > m->peer->generation[page])
        p_record(m->peer,page,entry.generation,entry.owner,entry.ownership);
    *x = (move_t){0};
    ownership_wake(m);
}

/* Fill whole windows, balancing the last two batches so an 8 KiB
 * object needs six fragments, not a seventh for a tiny tail. */
static uint32_t amount(const move_t *x, const will_wcp_peer_limits_t *l) {
    uint32_t left = x->next.bytes - x->offset;
    uint32_t limit = l->max_message - HEADER;
    if (!l->compact && limit > BATCH)
        limit = BATCH;
    if (left <= limit)
        return left;
    if (l->compact && left <= 2 * limit) {
        uint32_t aligned = (limit + HEADER) / l->payload_stride * l->payload_stride - HEADER;
        if (aligned && left - aligned <= limit)
            return aligned;
    }
    return limit;
}

static uint32_t checksum(const uint8_t *data, uint32_t length) {
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(0, data, length);
#else
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *data++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1)));
    }
    return ~crc;
#endif
}

#include "peer_pages.inc"

static void delivered(will_wcp_status_t status, void *ctx) {
    move_t *x = ctx;
    x->ticket = 0;
    if (x->failed)
        x->told = status == WILL_WCP_OK;
    else if (status != WILL_WCP_OK)
        x->failed = 1;
    ownership_wake(x->memory);
}

static void pushed(will_wcp_status_t status, void *ctx) {
    move_t *x = ctx;
    delivered(status, ctx);
    if (status == WILL_WCP_OK)
        x->offset += x->batch;
}

static will_wcp_status_t control(will_wdsm_memory_t *m, move_t *x, uint8_t peer,
                                 will_wcp_type_t type) {
    const will_wcp_options_t options = {WILL_WCP_P0, true, x->sequence};
    uint8_t data[SESSION + 4];
    memcpy(data, x->session, SESSION);
    size_t length = SESSION;
    if (type == WILL_WCP_MOVE_TRANSFER) {
        uint64_t now = memory_now(m);
        if (now >= x->deadline)
            return WILL_WCP_TIMEOUT;
        will_write_le(data + SESSION, x->deadline - now, 4);
        length += 4;
    } else if (type == WILL_WCP_MOVE_FAILED)
        data[length++] = x->failed;
    /* A timeout report must still be able to leave after the local deadline. */
    uint64_t deadline = type == WILL_WCP_MOVE_FAILED ? 0 : x->deadline;
    will_wcp_reservation_t handle;
    uint8_t *payload;
    will_wcp_status_t status =
        will_wcp_tx_reserve(m->net, peer, type, length, &options, deadline, &handle, &payload);
    if (status != WILL_WCP_OK)
        return status;
    memcpy(payload, data, length);
    status = will_wcp_tx_submit(handle, delivered, x, &x->ticket);
    if (status != WILL_WCP_OK)
        will_wcp_tx_release(handle);
    return status;
}

/* Called only by the coordinator after unanimous PREPARE. A transport ACK
 * never substitutes for the destination's explicit readiness. */
static will_wcp_status_t progress(void *ctx, uint32_t sequence, uint8_t page) {
    will_wdsm_memory_t *m = ctx;
    move_t *x = move_by_page(m->managed, page);
    if (!x || x->sequence != sequence)
        return WILL_WCP_REJECTED;
    if (!x->source || !x->next.owner)
        return WILL_WCP_OK;
    if (x->failed)
        return WILL_WCP_REJECTED;
    if (x->direct)
        return x->ready ? WILL_WCP_OK : WILL_WCP_BUSY;
    if (!x->authorized) {
        if (x->source != m->local) {
            will_wcp_status_t status = control(m, x, x->source, WILL_WCP_MOVE_TRANSFER);
            if (status != WILL_WCP_OK)
                return status;
        }
        x->authorized = true;
        trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_AUTH);
    }
    return x->ready ? WILL_WCP_OK : WILL_WCP_BUSY;
}

static bool pending(const will_wdsm_memory_t *m, const move_t *x) {
    will_resource_t current;
    uint8_t target;
    return x->sequence && x->source && x->next.owner &&
           will_txn_pending(m->txn, x->page, &current, &target) && target == x->next.owner &&
           current.owner == x->source;
}

static bool connected(const will_wdsm_memory_t *m, uint8_t peer) {
    will_wcp_node_status_t status;
    return will_wcp_node_status(m->net, peer, &status) && status.online &&
           status.epoch == will_txn_view(m->txn)->epoch[peer];
}

static void pin_poll(will_wdsm_memory_t *m);
static void fetch_poll(will_wdsm_memory_t *m, uint64_t now);
static bool fetch_reply_poll(will_wdsm_memory_t *m, uint64_t now);

void will_wdsm_sparse_send(will_wdsm_memory_t *m, bool enabled) {
    if (m && m->managed)
        m->managed->sparse_send = enabled;
}

static unsigned fragments(unsigned size, const will_wcp_peer_limits_t *limits) {
    return size <= limits->single_payload ? 1 :
           (size + limits->payload_stride - 1) / limits->payload_stride;
}

static void move_poll(will_wdsm_memory_t *m, move_t *x, uint64_t now) {
    struct ownership *state = m->managed;
    uint8_t leader = memory_leader(m);
    if (x->ticket || !pending(m, x))
        return;
    bool report = m->local != leader &&
        (m->local == x->source || m->local == x->next.owner);
    if (!x->failed && now >= x->deadline) {
        if (!report)
            return;
        x->failed = 4;
        x->retry = now;
    }
    if (now < x->retry)
        return;
    if (x->failed) {
        if (!x->told && report) {
            control(m, x, leader, WILL_WCP_MOVE_FAILED);
            x->retry = now + 20;
        }
        return;
    }
    if (report && m->local == x->next.owner && x->ready && !x->reported) {
        will_wcp_status_t status = control(m, x, leader, WILL_WCP_MOVE_READY);
        x->reported = status == WILL_WCP_OK;
        x->failed = !x->reported && status != WILL_WCP_BUSY;
        if (status == WILL_WCP_BUSY)
            x->retry = now + 4;
        return;
    }
    if (m->local == x->next.owner && !x->ready && !connected(m, x->source)) {
        x->failed = 5;
        return;
    }
    bool combined = m->local == x->source && will_txn_combined(m->txn, x->sequence, NULL);
    if (combined && !x->authorized) {
        x->authorized = true;
        trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_AUTH);
    }
    if (m->local != x->source || !x->authorized || x->offset == x->next.bytes)
        return;
    will_wcp_peer_limits_t limits;
    if (!connected(m, x->next.owner) || !will_wcp_peer_limits(m->net, x->next.owner, &limits)) {
        x->failed = 5;
        return;
    }
    if (limits.max_message <= HEADER) {
        x->failed = 5;
        return;
    }
    uint32_t n = amount(x, &limits);
    unsigned prefix = HEADER + (combined ? WILL_TXN_PREPARE_BYTES : 0);
    unsigned wire = n;
    uint8_t mask[SPARSE_MASK];
    if (state->sparse_send && !state->window.storage && n == SPARSE_PAGE &&
        x->next.bytes == n && limits.payload_stride) {
        unsigned size = sparse_plan(state->objects[x->page].ram.data, mask);
        if (size < n && fragments(prefix + size, &limits) < fragments(prefix + n, &limits))
            wire = size;
    }
    const will_wcp_options_t options = {x->next.bytes > BATCH ? WILL_WCP_P2 : WILL_WCP_P1, true,
                                        x->sequence};
    will_wcp_reservation_t handle;
    uint8_t *frame;
    will_wcp_status_t status =
        will_wcp_tx_reserve(m->net, x->next.owner,
                            combined ? WILL_WCP_MOVE_PREPARED : WILL_WCP_MOVE_DATA,
                            prefix + wire, &options,
                            x->deadline, &handle, &frame);
    if (status == WILL_WCP_BUSY) {
        state->stats.pool_busy++;
        x->backoff = !x->backoff ? 2 : x->backoff >= 16 ? 20 : x->backoff * 2;
        x->retry = now + x->backoff;
        return;
    }
    if (status != WILL_WCP_OK) {
        x->failed = 1;
        return;
    }
    x->backoff = 0;
    if (combined) {
        if (n != x->next.bytes || !will_txn_combined(m->txn, x->sequence, frame)) {
            will_wcp_tx_release(handle);
            x->failed = 1;
            return;
        }
        frame += WILL_TXN_PREPARE_BYTES;
    }
    if (state->window.storage) {
        if (!will_mmu_copy(&state->window, x->page, x->offset, frame + HEADER, n, false)) {
            will_wcp_tx_release(handle);
            x->failed = 2;
            return;
        }
    } else if (wire < n) {
        sparse_pack(frame + HEADER, state->objects[x->page].ram.data, mask);
    } else
        memcpy(frame + HEADER, state->objects[x->page].ram.data + x->offset, n);
    memcpy(frame, x->session, SESSION);
    will_write_le(frame + SESSION, wire < n ? UINT32_MAX : x->offset, 4);
    will_write_le(frame + SESSION + 4, checksum(wire < n ? state->objects[x->page].ram.data :
                                                      frame + HEADER, n), 4);
    x->batch = n;
    status = will_wcp_tx_submit(handle, pushed, x, &x->ticket);
    if (status != WILL_WCP_OK) {
        will_wcp_tx_release(handle);
        x->failed = 1;
        return;
    }
    trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_DATA);
    if (wire < n) {
        state->stats.sparse_sent++;
        state->stats.sparse_saved += n - wire;
    }
    state->stats.migration_batches++;
    state->stats.migration_bytes += n;
    state->stats.copied_bytes += wire;
}

void ownership_poll(will_wdsm_memory_t *m) {
    pin_poll(m);
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    will_fault_poll(m);
#endif
    struct ownership *state = m->managed;
    uint64_t now = memory_now(m);
    if (m->peer) p_poll(m,now);
    uint64_t gap = state->last_poll ? now - state->last_poll : 0;
    if (gap > state->stats.max_service_gap_ms)
        state->stats.max_service_gap_ms = gap > UINT32_MAX ? UINT32_MAX : (uint32_t)gap;
    state->last_poll = now;
    uint32_t progress = will_wcp_progress(m->net);
    if (progress != state->transport_progress) {
        state->transport_progress = progress;
        /* Transport completion or receive may have released a payload slot.
         * Reconsider both classes together instead of letting a timer phase
         * repeatedly favor the same class. Fixed retry bounds cover other
         * BUSY reasons when transport has no notification. */
        for (unsigned i = 0; i < FETCH_SLOTS; ++i)
            if (!state->fetches[i].submitted)
                state->fetches[i].retry = now;
        for (unsigned i = 0; i < WILL_WCP_MAX_NODES; ++i)
            for (unsigned j = 0; j < FETCH_SLOTS; ++j)
                state->replies[i][j].retry = now;
        for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
            if (state->moves[i].backoff)
                state->moves[i].retry = now;
    }
    fetch_poll(m, now);
    bool fetch_sent_first = state->prefer_fetch;
    if (fetch_sent_first && fetch_reply_poll(m, now))
        state->prefer_fetch = false;
    unsigned first = state->move_cursor;
    state->move_cursor = (first + 1) % WILL_TXN_MAX_IN_FLIGHT;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        move_t *x = &state->moves[(first + i) % WILL_TXN_MAX_IN_FLIGHT];
        uint8_t failed = x->failed;
        uint32_t before = x->ticket;
        move_poll(m, x, now);
        if (!before && x->ticket)
            state->prefer_fetch = true;
        if (failed != x->failed)
            ownership_wake(m);
    }
    if (!fetch_sent_first && fetch_reply_poll(m, now))
        state->prefer_fetch = false;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    /* All scheduling/feedback is queued, but do not delay runnable
     * applications behind a background scrub slice. */
    will_fault_flush(m);
#endif
    /* Run one maintenance slice after serving application and network work. */
    if (state->scrub_depth && now >= state->scrub_due) {
        scrub_step(state);
        state->scrub_due = now + SCRUB_INTERVAL_MS;
    }
}

static bool same_bytes(struct ownership *state, move_t *x, uint32_t offset, const uint8_t *data,
                       uint32_t n) {
    if (!state->window.storage)
        return !memcmp(x->staging.data + offset, data, n);
    uint8_t chunk[128];
    while (n) {
        uint32_t count = n < sizeof(chunk) ? n : sizeof(chunk);
        if (!will_mmu_copy(&state->window, x->page, offset, chunk, count, false))
            return false;
        if (memcmp(chunk, data, count))
            return false;
        offset += count;
        data += count;
        n -= count;
    }
    return true;
}

static bool fetch_receive(will_wdsm_memory_t *, const will_wcp_message_t *);

static bool reject_batch(will_wdsm_memory_t *m, move_t *x, uint8_t reason) {
    /* A lost READY can still own the control ticket. Stop retransmitting
     * it before sending the failure notice via the same ticket. */
    x->failed = reason;
    if (x->reported && x->ticket)
        will_wcp_cancel(m->net, x->ticket);
    ownership_wake(m);
    return false;
}

static bool receive(will_wcp_t *net, const will_wcp_message_t *msg, void *ctx) {
    (void)net;
    will_wdsm_memory_t *m = ctx;
    if (msg->type == WILL_WCP_MEM_FETCH || msg->type == WILL_WCP_MEM_FETCH_RESULT ||
        msg->type == WILL_WCP_MEM_FETCH_BATCH)
        return fetch_receive(m, msg); /* fetch_check blocks guarded page0 */
    /* Legacy data moves cannot be accepted in this two-board P2P fixture.
     * Ordinary pages retain normal P2P move and allocation/free control. */
    if(will_page_pool_fixture(&m->managed->pool))return false;
    if (!msg->transaction)
        return false;
    will_wcp_message_t copy;
    if (msg->type == WILL_WCP_MOVE_PREPARED) {
        const uint8_t *p = msg->data;
        const unsigned prefix = WILL_TXN_PREPARE_BYTES;
        if (msg->length <= prefix + HEADER || msg->peer != memory_leader(m) ||
            !connected(m, msg->peer) || !m->managed->pooled ||
            !will_gaddr_staged(m->directory, p))
            return false;
        const uint8_t *data = p + prefix;
        uint32_t n = msg->length - prefix - HEADER;
        will_resource_t old;
        uint32_t offset = will_read_le(data + SESSION, 4);
        bool sparse = offset == UINT32_MAX;
        if ((sparse ? SPARSE_PAGE : n) != will_read_le(p + 14, 4) ||
            (sparse ? (m->managed->window.storage || !sparse_valid(data + HEADER, n)) : offset != 0) ||
            !will_txn_get(m->txn, p[8], &old) || old.owner != msg->peer ||
            will_read_le(data, 8) != will_txn_view(m->txn)->epoch[msg->peer] ||
            memcmp(data + 8, p, 4))
            return false;
        copy = *msg;
        copy.type = WILL_WCP_PREPARE;
        copy.length = prefix;
        m->managed->accepting = msg->transaction;
        bool accepted = will_txn_receive_prepare(m->txn, &copy);
        m->managed->accepting = 0;
        if (!accepted)
            return false;
        copy.type = WILL_WCP_MOVE_DATA;
        copy.data = data;
        copy.length = HEADER + n;
        msg = &copy;
    }
    move_t *x = move_by_sequence(m->managed, msg->transaction);
    if (!x || !pending(m, x) || !connected(m, msg->peer) ||
        msg->length < SESSION || memcmp(msg->data, x->session, SESSION))
        return false;
    if (msg->type == WILL_WCP_MOVE_TRANSFER) {
        if (x->direct || msg->length != SESSION + 4 || msg->peer != memory_leader(m) || m->local != x->source)
            return false;
        uint64_t end = memory_now(m) + will_read_le(msg->data + SESSION, 4);
        if (end < x->deadline)
            x->deadline = end;
        x->authorized = true;
        trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_AUTH);
        ownership_wake(m);
        return true;
    }
    if (msg->type == WILL_WCP_MOVE_FAILED) {
        if (m->local != memory_leader(m) || msg->length != SESSION + 1 ||
            (msg->peer != x->source && msg->peer != x->next.owner) || !msg->data[SESSION] ||
            msg->data[SESSION] > 5)
            return false;
        x->failed = msg->data[SESSION];
        ownership_wake(m);
        return true;
    }
    if (msg->type == WILL_WCP_MOVE_READY) {
        if (msg->length != SESSION || m->local != memory_leader(m) || msg->peer != x->next.owner ||
            !x->authorized)
            return false;
        x->ready = true;
        trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_READY);
        ownership_wake(m);
        return true;
    }
    if (msg->type != WILL_WCP_MOVE_DATA || msg->peer != x->source ||
        m->local != x->next.owner || msg->length <= HEADER || x->failed)
        return false;
    uint32_t n = msg->length - HEADER;
    uint32_t offset = will_read_le(msg->data + SESSION, 4);
    uint32_t crc = will_read_le(msg->data + SESSION + 4, 4);
    bool sparse = offset == UINT32_MAX;
    if (sparse) {
        /* Never patch an old replica. Only a complete frozen page can use
         * this marker, and the CRC covers all reconstructed bytes. */
        if (m->managed->window.storage || x->next.bytes != SPARSE_PAGE ||
            (x->offset && x->offset != SPARSE_PAGE) ||
            !sparse_unpack(x->staging.data, msg->data + HEADER, n, x->offset != 0) ||
            checksum(x->staging.data, SPARSE_PAGE) != crc)
            return reject_batch(m, x, 3);
        if (x->offset) {
            ++m->managed->stats.duplicate_batches;
            return true;
        }
        ++m->managed->stats.sparse_received;
        n = SPARSE_PAGE;
        offset = 0;
    } else if (offset > x->offset || n > x->next.bytes - offset ||
               checksum(msg->data + HEADER, n) != crc) {
        return reject_batch(m, x, 3);
    }
    if (offset < x->offset) {
        if (n > x->offset - offset ||
            !same_bytes(m->managed, x, offset, msg->data + HEADER, n)) {
            return reject_batch(m, x, 3);
        }
        ++m->managed->stats.duplicate_batches;
        return true;
    }
    trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_DATA);
    m->managed->stats.copied_bytes += n;
    if (m->managed->window.storage) {
        if (!will_mmu_copy(&m->managed->window, x->page, x->offset,
                           (void *)(msg->data + HEADER), n, true)) {
            return reject_batch(m, x, 2);
        }
    } else if (!sparse)
        memcpy(x->staging.data + x->offset, msg->data + HEADER, n);
    x->offset += n;
    if (x->offset == x->next.bytes) {
        if (m->managed->window.storage && !will_mmu_sync(&m->managed->window, x->page)) {
            return reject_batch(m, x, 2);
        }
        x->ready = true;
        trace_event(m, x->sequence, x->page, WILL_WDSM_TRACE_READY);
        ownership_wake(m);
    }
    return true;
}

static bool published(void *ctx, uint8_t page, will_resource_t entry) {
    struct ownership *state = ctx;
    return state->objects[page].state == VALID &&
           (!state->pooled || will_page_pool_test(&state->pool.valid, page)) &&
           matches(&state->objects[page], entry.generation, entry.ownership, entry.bytes);
}

void will_wdsm_stats(const will_wdsm_memory_t *m, will_wdsm_stats_t *out) {
    if (!m || !out)
        return;
    *out = m->managed->stats;
    if (m->managed->pooled) {
        const will_page_pool_t *pool = &m->managed->pool;
        out->backing_pages = WILL_POOL_PAGES;
        out->allocated_pages = will_page_pool_count(&pool->allocated);
        out->resident_pages = will_page_pool_count(&pool->mapped);
        out->dirty_pages = will_page_pool_count(&pool->dirty);
        out->segment_hits = pool->hits;
        out->segment_misses = pool->misses;
        out->segment_replacements = pool->replacements;
    }
    out->queue_wait_ms = will_gaddr_queue_wait(m->directory);
    out->nvs_commits = will_txn_saves(m->txn);
    out->scrub_queue_depth = m->managed->scrub_depth;
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; ++i)
        out->poisoned_pages += m->managed->objects[i].state == POISONED;
}

static const will_wcp_type_t types[] = {WILL_WCP_MOVE_TRANSFER, WILL_WCP_MOVE_DATA,
                                        WILL_WCP_MOVE_READY,    WILL_WCP_MOVE_FAILED,
                                        WILL_WCP_MEM_FETCH,     WILL_WCP_MEM_FETCH_RESULT,
                                        WILL_WCP_MEM_FETCH_BATCH, WILL_WCP_MOVE_PREPARED};
bool ownership_start(will_wdsm_memory_t *m) {
    m->managed = calloc(1, sizeof(*m->managed));
    if (!m->managed)
        return false;
    atomic_init(&m->managed->pin_phase, 0);
    /* The production 256×4 KiB profile reserves its entire backing capacity.
     * Larger/legacy laboratory objects retain their existing extent backend. */
    if (WILL_TXN_RESOURCES == WILL_POOL_PAGES &&
        will_gaddr_page_size(m->directory) == WILL_POOL_PAGE_BYTES) {
        if (!will_page_pool_open(&m->managed->pool)) {
            free(m->managed);
            m->managed = NULL;
            return false;
        }
        m->managed->pooled = true;
    }
#ifdef ESP_PLATFORM
    m->managed->service = xTaskGetCurrentTaskHandle();
    m->managed->pin_signal = xSemaphoreCreateBinaryStatic(&m->managed->pin_storage);
    if (m->local == memory_leader(m)) {
        for (unsigned page = 0; page < WILL_TXN_RESOURCES; ++page) {
            will_resource_t e;
            if (will_txn_get(m->txn, page, &e) && e.owner == m->local && e.bytes)
                ESP_LOGE("wdsm",
                         "recovered_without_ram page=%u gen=%lu owner_ver=%lu bytes=%lu", page,
                         (unsigned long)e.generation, (unsigned long)e.ownership,
                         (unsigned long)e.bytes);
        }
    }
#else
    m->managed->service = pthread_self();
    if (pthread_mutex_init(&m->managed->pin_lock, NULL)) {
        will_page_pool_close(&m->managed->pool);
        free(m->managed);
        m->managed = NULL;
        return false;
    }
    if (pthread_cond_init(&m->managed->pin_signal, NULL)) {
        pthread_mutex_destroy(&m->managed->pin_lock);
        will_page_pool_close(&m->managed->pool);
        free(m->managed);
        m->managed = NULL;
        return false;
    }
#endif
    const will_txn_participant_t hooks = {m, prepare, progress, finish};
    if (!(m->managed->pooled ? will_txn_direct_participant(m->txn, &hooks)
                             : will_txn_participant(m->txn, &hooks)))
        goto fail;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (!will_wcp_register(m->net, types[i], receive, m)) {
            while (i)
                will_wcp_register(m->net, types[--i], NULL, NULL);
            will_txn_participant(m->txn, NULL);
            goto fail;
        }
    }
    if (will_page_pool_guarded_range(&m->managed->pool) && !will_txn_peer_pages(m->txn)) {
        for (size_t i=0;i<sizeof(types)/sizeof(types[0]);++i)
            will_wcp_register(m->net,types[i],NULL,NULL);
        will_txn_participant(m->txn,NULL);
        goto fail;
    }
    if (!p_start(m)) {
        for (size_t i=0;i<sizeof(types)/sizeof(types[0]);++i)
            will_wcp_register(m->net,types[i],NULL,NULL);
        will_txn_participant(m->txn,NULL);
        goto fail;
    }
    will_gaddr_publication_check(m->directory, published, m->managed);
    will_gaddr_staging(m->directory, offer_page, discard_page);
    return true;
fail:
#ifdef ESP_PLATFORM
    vSemaphoreDelete(m->managed->pin_signal);
#else
    pthread_cond_destroy(&m->managed->pin_signal);
    pthread_mutex_destroy(&m->managed->pin_lock);
#endif
    will_page_pool_close(&m->managed->pool);
    free(m->managed);
    m->managed = NULL;
    return false;
}

void ownership_stop(will_wdsm_memory_t *m) {
    m->managed->stopping = true;
    p_stop(m);
    will_wdsm_trace_enable(m, false);
    will_gaddr_staging(m->directory, NULL, NULL);
    will_gaddr_publication_check(m->directory, NULL, NULL);
    for (unsigned i = 0; i < FETCH_SLOTS; ++i)
        if (m->managed->fetches[i].done)
            fetch_finish(m, &m->managed->fetches[i], WILL_ERR_CANCELLED);
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    will_fault_stop(m);
#endif
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        will_wcp_register(m->net, types[i], NULL, NULL);
    will_txn_participant(m->txn, NULL);
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        move_t *x = &m->managed->moves[i];
        will_wcp_cancel(m->net, x->ticket);
        release_extent(m->managed, x->page, &x->staging);
    }
    for (unsigned i = 0; i < WILL_TXN_RESOURCES; i++)
        release_extent(m->managed, i, &m->managed->objects[i].ram);
    /* No future poll after shutdown. Clear the backing store before it
     * returns to the allocator, including partially scrubbed pages. */
    will_mmu_window_t *window = &m->managed->window;
    if (window->storage) {
        for (unsigned i = 0; i < window->pages; ++i) {
#ifdef CONFIG_WILL_PMA_BUDDY
            if (!(will_pma_stats().resident & (1u<<i))) continue;
#endif
            if (!will_mmu_access(window, i, false) ||
                !will_mmu_copy(window, i, 0, NULL, window->page_size, true) ||
                !will_mmu_sync(window, i))
                abort();
        }
    }
    will_mmu_close(window);
#ifdef ESP_PLATFORM
    vSemaphoreDelete(m->managed->pin_signal);
#else
    pthread_cond_destroy(&m->managed->pin_signal);
    pthread_mutex_destroy(&m->managed->pin_lock);
#endif
    will_page_pool_close(&m->managed->pool);
    free(m->managed);
    m->managed = NULL;
}

will_status_t will_mem_alloc(will_wdsm_memory_t *m, uint32_t size, will_mem_ref_t *out,
                             uint16_t timeout, will_gaddr_done_t done, void *ctx) {
    if (!m || !m->managed || !size || !out || !timeout || !done ||
        size > will_gaddr_page_size(m->directory))
        return WILL_ERR_INVALID;
    bool fixture=will_page_pool_fixture(&m->managed->pool);
    if (m->peer) size = WILL_POOL_PAGE_BYTES;
    bool pending_local = false;
#ifdef CONFIG_WILL_PMA_BUDDY
    unsigned available = 0;
#endif
    /* The 256-page pool has 16 software groups. Prefer a different pair
     * per node, then wrap across the entire directory without a hard quota. */
    unsigned start = m->managed->pooled
        ? (m->local - 1u) * (WILL_TXN_RESOURCES / WILL_WCP_MAX_NODES) : 0;
    for (unsigned step = 0; step < WILL_TXN_RESOURCES; step++) {
        unsigned i = (start + step) % WILL_TXN_RESOURCES;
        if(fixture && !range_guarded(m) && i==0 && m->local!=memory_leader(m))continue;
        will_page_entry_t entry;
        will_status_t status = will_gaddr_query(m->directory, i, &entry);
        if (status != WILL_OK)
            return status;
        if (m->managed->objects[i].state == SCRUBBING ||
            m->managed->objects[i].state == POISONED || entry.state != WILL_PAGE_FREE ||
            entry.generation == UINT32_MAX)
            continue;
        if (will_gaddr_local_pending(m->directory, i)) {
            pending_local = true;
            continue;
        }
#ifdef CONFIG_WILL_PMA_BUDDY
        available |= 1u << i;
    }
    if (available) {
        unsigned i = will_buddy_take(available, m->managed->window.storage ?
                                     will_pma_stats().eligible : 0);
        will_page_entry_t entry;
        will_status_t status = will_gaddr_query(m->directory, i, &entry);
        if (status != WILL_OK) return status;
#endif
        will_gaddr_t base;
        if (!will_gaddr_page_base(m->directory, i, &base))
            return WILL_ERR_INVALID;
        status = will_gaddr_change(m->directory, i, WILL_ADDR_ALLOC, size, &entry, timeout,
                                   done, ctx);
        if (status == WILL_OK)
            *out = (will_mem_ref_t){base, entry.generation + 1};
        return status;
    }
    return pending_local ? WILL_ERR_BUSY : WILL_ERR_NO_SPACE;
}

static will_status_t lookup(will_wdsm_memory_t *m, will_mem_ref_t ref, will_page_id_t *page,
                            will_page_entry_t *entry) {
    uint32_t offset;
    if (!m || !m->managed || !will_gaddr_locate(m->directory, ref.address, page, &offset) ||
        offset)
        return WILL_ERR_INVALID;
    will_status_t status = will_gaddr_query(m->directory, *page, entry);
    if (status==WILL_ERR_OFFLINE && m->peer) {
        peer_hint_t snapshot=p_route(m->peer,*page), *r=&snapshot;
        const will_member_view_t *v=will_txn_view(m->txn);
        if (r->gen && r->gen==ref.generation && r->bytes && r->node<=WILL_WCP_MAX_NODES) {
            *entry=(will_page_entry_t){.owner=r->node,.generation=r->gen,.ownership=r->serial,
                .bytes=r->bytes,.state=m->managed->objects[*page].state==FROZEN ?
                  WILL_PAGE_MIGRATING:WILL_PAGE_OWNED,.view=v->version,.leader=v->leader,
                .master_epoch=v->epoch[v->leader.leader_id]};
            status=WILL_OK;
        }
    }
    if (status != WILL_OK)
        return status;
    if (entry->state == WILL_PAGE_RESERVED || entry->state == WILL_PAGE_MIGRATING ||
        entry->state == WILL_PAGE_RECLAIMING)
        return WILL_ERR_BUSY;
    if (entry->generation != ref.generation || !entry->bytes)
        return WILL_ERR_STALE;
    return WILL_OK;
}

static will_status_t local(will_wdsm_memory_t *m, will_page_id_t page,
                           const will_page_entry_t *entry) {
    if (p_locked(m,page) || (m->managed->pinned && m->managed->pin_page == page))
        return WILL_ERR_BUSY;
    if (entry->owner != m->local)
        return WILL_ERR_REJECTED;
    object_t *obj = &m->managed->objects[page];
    if (obj->state != VALID || !matches(obj, entry->generation, entry->ownership, entry->bytes))
        return WILL_ERR_NOT_FOUND;
    if (m->managed->pooled &&
        will_page_pool_access(&m->managed->pool, page,
          m->managed->pinned ? m->managed->pin_page : WILL_POOL_PAGES) != obj->ram.data)
        return WILL_ERR_IO;
#ifdef CONFIG_WILL_PMA_BUDDY
    if (m->managed->window.storage && !will_mmu_access(&m->managed->window,page,true))
        return WILL_ERR_IO;
#endif
    return WILL_OK;
}

bool will_mem_peer_online(const will_wdsm_memory_t *m) { return m && m->peer && p_online(m); }
will_status_t will_mem_peer_local(will_wdsm_memory_t *m,will_mem_ref_t ref,will_page_entry_t *e) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    if(!m || !m->peer || !e) return WILL_ERR_UNSUPPORTED;
    will_page_id_t pg;
    will_status_t rc=lookup(m,ref,&pg,e);
    return rc==WILL_OK?local(m,pg,e):rc;
}
will_status_t will_mem_acquire(will_wdsm_memory_t *m, will_mem_ref_t ref, uint16_t timeout,
                               will_gaddr_done_t done, void *ctx) {
    if (!timeout || !done)
        return WILL_ERR_INVALID;
    if (m && m->peer) return p_acquire(m,ref,timeout,done,ctx);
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
    return will_gaddr_change(m->directory, page, WILL_ADDR_MOVE, entry.bytes, &entry, timeout,
                             done, ctx);
}

will_status_t will_mem_free(will_wdsm_memory_t *m, will_mem_ref_t ref, uint16_t timeout,
                            will_gaddr_done_t done, void *ctx) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t status = lookup(m, ref, &page, &entry);
    if (status != WILL_OK)
        return status;
    if (m->peer) {
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if(will_fault_pinned(m,page))return WILL_ERR_BUSY;
#endif
        if (entry.owner!=m->local || !p_live_object(m,page,ref.generation))
            return WILL_ERR_REJECTED;
        will_page_entry_t anchor;
        status=will_gaddr_anchor(m->directory,page,&anchor);
        if (status!=WILL_OK) return status;
        if (p_locked(m,page)) return WILL_ERR_BUSY;
        return p_free_away(m,page,&entry,&anchor,timeout,done,ctx);
    }
    return will_gaddr_change(m->directory, page, WILL_ADDR_FREE, entry.bytes, &entry, timeout,
                             done, ctx);
}

static will_status_t local_bytes(will_wdsm_memory_t *m, will_mem_ref_t ref,
                                 uint32_t offset, uint32_t size, uint8_t **data,
                                 will_page_id_t *out_page) {
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t status = lookup(m, ref, &page, &entry);
    if (status != WILL_OK)
        return status;
    status = local(m, page, &entry);
    if (status != WILL_OK)
        return status;
    if (!will_range_valid((will_range_t){offset, size}, entry.bytes))
        return WILL_ERR_INVALID;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (will_fault_pinned(m, page))
        return WILL_ERR_BUSY;
#endif
    *data = m->managed->objects[page].ram.data + offset;
    if (out_page) *out_page = page;
    return WILL_OK;
}

will_status_t will_mem_read(will_wdsm_memory_t *m, will_mem_ref_t ref, uint32_t offset,
                            void *out, uint32_t size) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    if (!out)
        return WILL_ERR_INVALID;
    uint8_t *data;
    will_page_id_t page;
    will_status_t status = local_bytes(m, ref, offset, size, &data, &page);
    if (status == WILL_OK) {
        if(range_guarded(m)){
            return will_page_pool_copy_live(&m->managed->pool,page,offset,out,size,false) ?
                WILL_OK:WILL_ERR_IO;
        }
        memcpy(out, data, size);
        return WILL_OK;
    }
    if (m->peer || status != WILL_ERR_OFFLINE || m->local != memory_leader(m))
        return status;
    uint32_t delta;
    will_resource_t e;
    struct ownership *state = m->managed;
    if (!will_gaddr_locate(m->directory, ref.address, &page, &delta) || delta ||
        !will_txn_get(m->txn, page, &e) || e.owner != m->local ||
        e.generation != ref.generation || !published(state, page, e) ||
        move_by_page(state, page) ||
        (state->pinned && state->pin_page == page) ||
        !will_range_valid((will_range_t){offset, size}, e.bytes))
        return WILL_ERR_OFFLINE;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (will_fault_pinned(m, page))
        return WILL_ERR_BUSY;
#endif
#ifdef CONFIG_WILL_PMA_BUDDY
    if (state->window.storage)
        return will_mmu_copy(&state->window,page,offset,out,size,false) ? WILL_OK : WILL_ERR_IO;
#endif
    if (state->pooled && will_page_pool_access(&state->pool, page,
            state->pinned ? state->pin_page : WILL_POOL_PAGES) != state->objects[page].ram.data)
        return WILL_ERR_IO;
    memcpy(out, state->objects[page].ram.data + offset, size);
    return WILL_OK;
}
static will_status_t writable(will_wdsm_memory_t *m) {
    if (m->peer) return WILL_OK; /* local() checked the unique published token */
    const will_member_view_t *view = will_txn_view(m->txn);
    will_node_mask_t participants = view->policy == WILL_MEMBER_ALL
        ? view->reachable : will_txn_participants(m->txn);
    will_node_mask_t required = will_member_bit(m->local) | will_member_bit(view->leader.leader_id);
    if ((participants & required) != required)
        return WILL_ERR_OFFLINE;
    if (view->policy == WILL_MEMBER_ALL && participants != view->roster)
        return WILL_ERR_OFFLINE;
    if (view->policy == WILL_MEMBER_QUORUM &&
        2 * __builtin_popcount(participants) <= __builtin_popcount(view->roster))
        return WILL_ERR_OFFLINE;
    for (uint8_t id = 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (id != m->local && (participants & will_member_bit(id)) &&
            !connected(m, id))
            return WILL_ERR_OFFLINE;
    return WILL_OK;
}

will_status_t will_mem_write(will_wdsm_memory_t *m, will_mem_ref_t ref, uint32_t offset,
                             const void *in, uint32_t size) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    if (!in)
        return WILL_ERR_INVALID;
    uint8_t *data;
    will_page_id_t page;
    will_status_t status = local_bytes(m, ref, offset, size, &data, &page);
    if (status != WILL_OK)
        return status;
    status = writable(m);
    if (status != WILL_OK) return status;
    if(range_guarded(m)){
        if(!will_page_pool_copy_live(&m->managed->pool,page,offset,(void *)in,size,true))
            return WILL_ERR_IO;
    }else memcpy(data, in, size);
    if (m->managed->pooled)
        will_page_pool_dirty(&m->managed->pool, page);
    return WILL_OK;
}

typedef struct {
    will_wdsm_memory_t *memory;
    will_mem_ref_t ref;
    will_mem_visit_t visit;
    will_gaddr_done_t resume;
    void *ctx;
    uint32_t offset;
} access_t;

static void *application_ptr(struct ownership *o, will_page_id_t page) {
    return o->window.application ? o->window.application + page * o->window.page_size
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
        if (status == WILL_OK && op.offset >= entry.bytes) status=WILL_ERR_INVALID;
        if (status == WILL_OK)
            status = local(op.memory, page, &entry);
        if (status == WILL_OK && op.visit && op.memory->managed->pooled)
            status = writable(op.memory);
        if (status == WILL_OK) {
            ptr = application_ptr(op.memory->managed, page);
            bytes = entry.bytes;
        }
    }
    if (op.resume) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        /* An asynchronous grant belongs to the exact parked fault, never
         * to another worker or a subsequent generation/scope. */
        if(range_guarded(op.memory) &&
           !will_fault_resolution_allowed(op.memory,op.ref,(uintptr_t)op.ref.address+op.offset))
            abort();
#endif
        if (status==WILL_OK && will_page_pool_guarded(&op.memory->managed->pool)) {
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
            if(range_guarded(op.memory))will_page_pool_dirty(&op.memory->managed->pool,page);
            else
#endif
            if (!will_page_pool_grant(&op.memory->managed->pool,page)) status=WILL_ERR_IO;
            else will_page_pool_dirty(&op.memory->managed->pool,page);
        }
        op.resume(status, page, op.ctx);
    }
    else {
        if (status == WILL_OK && op.memory->managed->pooled)
            will_page_pool_dirty(&op.memory->managed->pool, page);
        op.visit(status, ptr, bytes, op.ctx);
    }
}

static will_status_t access_request(will_wdsm_memory_t *m, will_mem_ref_t ref, uint16_t timeout,
                                    will_mem_visit_t visit, will_gaddr_done_t resume, void *ctx,
                                    uint32_t offset) {
    /* Local hits require neither a transaction nor a heap allocation. */
    will_page_id_t page;
    will_page_entry_t entry;
    will_status_t result = lookup(m, ref, &page, &entry);
    bool deferred=m->peer && (result==WILL_ERR_OFFLINE || result==WILL_ERR_BUSY);
    if (result != WILL_OK && !deferred)
        return result;
    if (!deferred && offset >= entry.bytes)
        return WILL_ERR_INVALID;
    if (!deferred && entry.owner == m->local) {
        result = local(m, page, &entry);
        if (result != WILL_OK)
            return result;
        if (visit && m->managed->pooled) {
            result = writable(m);
            if (result != WILL_OK) return result;
        }
        if (resume) {
            if (will_page_pool_guarded(&m->managed->pool)) {
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
                if(!range_guarded(m))
#endif
                if (!will_page_pool_grant(&m->managed->pool,page)) return WILL_ERR_IO;
                will_page_pool_dirty(&m->managed->pool,page);
            }
            resume(WILL_OK, page, ctx);
        }
        else {
            if (m->managed->pooled) will_page_pool_dirty(&m->managed->pool, page);
            visit(WILL_OK, application_ptr(m->managed, page), entry.bytes, ctx);
        }
        return WILL_OK;
    }
    access_t *op = malloc(sizeof(*op));
    if (!op)
        return WILL_ERR_NO_SPACE;
    *op = (access_t){m, ref, visit, resume, ctx, offset};
    will_status_t status = will_mem_acquire(m,ref,timeout,acquired,op);
    if (status != WILL_OK)
        free(op);
    return status;
}

will_status_t will_vmem_access(will_wdsm_memory_t *m, will_mem_ref_t ref, uint16_t timeout,
                               will_mem_visit_t visit, void *ctx) {
    if(fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    if (!m || !visit || !timeout)
        return WILL_ERR_INVALID;
    return access_request(m, ref, timeout, visit, NULL, ctx, 0);
}

#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
#include "willos/mm/pair_guard.h"
/* CHECK already runs in the owner. Grant only an independently verified
 * live local holder; for all remote/frozen/stale cases keep hardware deny.
 * The worker therefore still faults and enters the real P2P path. */
bool will_guard_range(const will_wdsm_memory_t *m){return range_guarded(m);}
#ifdef CONFIG_WILL_WDSM_MULTI_FAULT
/* Exact late-join extension of an active custody request, not a reissue.
 * access_t is the only p_acquire callback payload accepted here. */
bool will_guard_fault_extend(will_wdsm_memory_t *m,will_mem_ref_t ref,
                             will_gaddr_done_t cb,void *ctx,uint64_t deadline){
    will_page_id_t page;uint32_t offset;
    if(!range_guarded(m) || !m->peer || !cb || !ctx ||
       !will_gaddr_locate(m->directory,ref.address,&page,&offset) || offset)return false;
    uint64_t now=memory_now(m);
    if(deadline<=now || deadline-now>UINT16_MAX)return false;
    for(unsigned i=0;i<PEER_SLOTS;++i){
        peer_wait_t *w=&m->peer->waits[i];
        if(!w->key.id || w->key.page!=page || w->key.gen!=ref.generation ||
           w->done!=acquired || !w->ctx || now>=w->deadline)continue;
        const access_t *a=w->ctx;
        if(a->memory!=m || a->ref.address!=ref.address || a->ref.generation!=ref.generation ||
           a->resume!=cb || a->ctx!=ctx)return false;
        if(deadline>w->deadline)w->deadline=deadline;
        return true;
    }
    return false;
}
void will_guard_scope_mark_dirty(will_wdsm_memory_t *m,will_page_id_t page){
    if(!range_guarded(m) || !will_page_pool_test(&m->managed->pool.valid,page))abort();
    will_page_pool_dirty(&m->managed->pool,page);
}
#endif
bool will_guard_end_scope(will_wdsm_memory_t *m){
    return range_guarded(m) && will_page_pool_end_scope(&m->managed->pool);
}
will_status_t will_guard_scope_validate(will_wdsm_memory_t *m,will_mem_ref_t ref,will_page_id_t *page,uint32_t *bytes,bool *local_eligible){
    will_page_entry_t e;
    if(!range_guarded(m) || !ref.generation || !page || !bytes || !local_eligible ||
       (will_gaddr_t)(uintptr_t)ref.address!=ref.address || will_mem_peer_guarded_pointer(m,ref)!=(void *)(uintptr_t)ref.address)return WILL_ERR_UNSUPPORTED;
    will_status_t rc=lookup(m,ref,page,&e);
    if(rc!=WILL_OK)return rc;
    if(e.state!=WILL_PAGE_OWNED || e.bytes!=WILL_POOL_PAGE_BYTES || ownership_pinned(m,*page))
        return WILL_ERR_BUSY;
    *local_eligible=false;
    if(e.owner==m->local){
        rc=local(m,*page,&e);
        if(rc!=WILL_OK)return rc;
        *local_eligible=true;
    }
    *bytes=e.bytes;
    return WILL_OK;
}
/* CHECK and this function run on the same single owner turn with the
 * worker parked. The caller has validated the entire declared scope,
 * selected only live local unpinned refs and ruled out duplicates. */
bool will_guard_scope_pregrant(will_wdsm_memory_t *m,const will_page_id_t *pages,unsigned count){
    if(!range_guarded(m) || count>3 || (count && !pages))return false;
    for(unsigned i=0;i<count;++i){
        if(!will_page_pool_grant(&m->managed->pool,pages[i])){
            /* Never release the worker with a partial authorization set. */
            if(!will_page_pool_end_scope(&m->managed->pool))abort();
            return false;
        }
        will_page_pool_dirty(&m->managed->pool,pages[i]);
    }
    return true;
}
bool will_pair_preflight_local(will_wdsm_memory_t *m,will_mem_ref_t ref){
    if(will_pair_guard_get_mode()!=3 || !m || !will_page_pool_guarded(&m->managed->pool))return false;
    will_page_id_t page;will_page_entry_t e;
    if(lookup(m,ref,&page,&e)!=WILL_OK || page!=0 || e.owner!=m->local || local(m,page,&e)!=WILL_OK)
        return false;
    if(!will_page_pool_grant(&m->managed->pool,page))return false;
    will_page_pool_dirty(&m->managed->pool,page);
    return true;
}
#endif
will_status_t will_vmem_resolve(will_wdsm_memory_t *m, will_mem_ref_t ref, uintptr_t fault,
                                uint16_t timeout, will_gaddr_done_t done, void *ctx) {
    if (!m || !timeout || !done)
        return WILL_ERR_INVALID;
    if (!will_mem_faultable(m))
        return WILL_ERR_UNSUPPORTED;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(range_guarded(m)&&!will_fault_resolution_allowed(m,ref,fault))return WILL_ERR_REJECTED;
#endif
    will_page_id_t page;
    uint32_t offset;
    if (will_page_pool_guarded(&m->managed->pool)) {
        uintptr_t origin=(uintptr_t)will_mem_peer_guarded_pointer(m,ref);
        if (!origin || fault<origin || fault-origin>=WILL_POOL_PAGE_BYTES)
            return WILL_ERR_INVALID;
        offset=(uint32_t)(fault-origin);
    } else if (!will_gaddr_locate(m->directory, fault, &page, &offset) ||
               fault - offset != ref.address) {
        return WILL_ERR_INVALID;
    }
    return access_request(m, ref, timeout, NULL, done, ctx, offset);
}

/* Master epoch, view, owner epoch, generation, ownership, page, offset, size. */
static void fetch_header(will_wdsm_memory_t *m, uint8_t *p, uint8_t page,
                         const will_page_entry_t *e, uint32_t offset, uint32_t n) {
    will_write_le(p, e->master_epoch, 8);
    will_write_le(p + 8, e->view, 4);
    will_write_le(p + 12, will_txn_view(m->txn)->epoch[e->owner], 8);
    will_write_le(p + 20, e->generation, 4);
    will_write_le(p + 24, e->ownership, 4);
    p[28] = page;
    will_write_le(p + 29, offset, 4);
    will_write_le(p + 33, n, 2);
}

static void fetch_sent(will_wcp_status_t status, void *ctx) {
    fetch_t *op = ctx;
    op->ticket = 0;
    if (status != WILL_WCP_OK)
        op->error = status == WILL_WCP_TIMEOUT   ? WILL_ERR_TIMEOUT
                    : status == WILL_WCP_OFFLINE ? WILL_ERR_OFFLINE
                                                 : WILL_ERR_REJECTED;
    ownership_wake(op->memory);
}

static will_status_t fetch_check(will_wdsm_memory_t *m, const uint8_t *p,
                                 will_page_entry_t *e) {
    will_page_id_t page = p[28];
    if(fixture_page(m,page)&&!range_guarded(m))return WILL_ERR_UNSUPPORTED; /* legacy fixture only */
    uint32_t offset = will_read_le(p + 29, 4), n = will_read_le(p + 33, 2);
    will_status_t rc = will_gaddr_query(m->directory, page, e);
    if (m->peer && rc==WILL_ERR_OFFLINE) {
        will_gaddr_t base;
        if (will_gaddr_page_base(m->directory,page,&base))
            rc=lookup(m,(will_mem_ref_t){base,will_read_le(p+20,4)},&page,e);
    }
    uint8_t expected[FETCH_HEADER];
    if (rc == WILL_OK) {
        fetch_header(m, expected, page, e, offset, n);
        if (memcmp(p, expected, FETCH_HEADER) || !e->bytes ||
            !will_range_valid((will_range_t){offset, n}, e->bytes))
            rc = WILL_ERR_STALE;
        else if (e->state != WILL_PAGE_OWNED)
            rc = WILL_ERR_BUSY;
    }
    return rc;
}

static will_wcp_status_t fetch_submit(will_wdsm_memory_t *m, fetch_t *op) {
    will_wcp_options_t opt = {WILL_WCP_P0, true, op->id};
    uint8_t *data;
    will_wcp_reservation_t handle;
    will_wcp_status_t result = will_wcp_tx_reserve(
        m->net, op->peer, WILL_WCP_MEM_FETCH, FETCH_HEADER, &opt, op->deadline,
        &handle, &data);
    if (result != WILL_WCP_OK)
        return result;
    memcpy(data, op->header, FETCH_HEADER);
    result = will_wcp_tx_submit(handle, fetch_sent, op, &op->ticket);
    if (result != WILL_WCP_OK)
        will_wcp_tx_release(handle);
    else
        op->submitted = true;
    return result;
}

/* A transport ticket belongs to the batch, never to one business call.
 * The IDs fence slot reuse; epoch/peer fence old connection completions. */
static void fetch_batch_sent(will_wcp_status_t status, void *ctx) {
    fetch_batch_t *batch = ctx;
    will_wdsm_memory_t *m = batch->memory;
    for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
        fetch_t *op = &m->managed->fetches[i];
        if (!batch->ids[i] || !op->done || op->id != batch->ids[i] ||
            op->peer != batch->peer || will_read_le(op->header + 12, 8) != batch->epoch)
            continue;
        if (status != WILL_WCP_OK)
            op->error = status == WILL_WCP_TIMEOUT ? WILL_ERR_TIMEOUT :
                        status == WILL_WCP_OFFLINE ? WILL_ERR_OFFLINE : WILL_ERR_REJECTED;
    }
    *batch = (fetch_batch_t){0};
    ownership_wake(m);
}

static will_wcp_status_t fetch_batch_submit(will_wdsm_memory_t *m,
                                           const unsigned *indices, unsigned count) {
    struct ownership *s = m->managed;
    fetch_t *first = &s->fetches[indices[0]];
    fetch_batch_t *batch = &s->batch;
    will_wcp_peer_limits_t limits;
    if (!will_wcp_peer_limits(m->net, first->peer, &limits))
        return WILL_WCP_OFFLINE;
    size_t length = 1 + count * FETCH_BATCH_ENTRY;
    if (batch->ticket || length > limits.single_payload)
        return WILL_WCP_INVALID;
    uint64_t deadline = first->deadline;
    for (unsigned i = 1; i < count; ++i)
        if (s->fetches[indices[i]].deadline > deadline)
            deadline = s->fetches[indices[i]].deadline;
    const will_wcp_options_t options = {WILL_WCP_P0, true, first->id};
    will_wcp_reservation_t handle;
    uint8_t *data;
    will_wcp_status_t result = will_wcp_tx_reserve(m->net, first->peer,
        WILL_WCP_MEM_FETCH_BATCH, length, &options, deadline, &handle, &data);
    if (result != WILL_WCP_OK)
        return result;
    *batch = (fetch_batch_t){.memory = m, .peer = first->peer,
                             .epoch = will_read_le(first->header + 12, 8)};
    data[0] = count;
    for (unsigned i = 0; i < count; ++i) {
        unsigned index = indices[i];
        fetch_t *op = &s->fetches[index];
        uint8_t *entry = data + 1 + i * FETCH_BATCH_ENTRY;
        will_write_le(entry, op->id, 4);
        memcpy(entry + 4, op->header, FETCH_HEADER);
        batch->ids[index] = op->id;
    }
    result = will_wcp_tx_submit(handle, fetch_batch_sent, batch, &batch->ticket);
    if (result != WILL_WCP_OK) {
        will_wcp_tx_release(handle);
        *batch = (fetch_batch_t){0};
    } else
        for (unsigned i = 0; i < count; ++i)
            s->fetches[indices[i]].submitted = true;
    return result;
}

/* Both immediate and deferred Fetch may end up at the live local owner.
 * In guarded range mode the canonical VA is normally DENY, so never pass it
 * to memcpy/span_copy. Stage privately; a failed bounded copy must leave the
 * caller's output untouched. The owner validates the current local token,
 * generation, lock, scope pin and range before any byte is read. */
static will_status_t local_fetch_copy(will_wdsm_memory_t *m, will_mem_ref_t ref,
    uint32_t offset, uint32_t length, void *out, const span_plan_t *plan) {
    uint8_t *data;
    will_page_id_t page;
    will_status_t rc=local_bytes(m,ref,offset,length,&data,&page);
    if(rc!=WILL_OK)return rc;
    if(range_guarded(m)){
        if(!will_page_pool_private_buffer(&m->managed->pool,out,plan?plan->packed:length))
            return WILL_ERR_INVALID;
        uint8_t *scratch=malloc(length);
        if(!scratch)return WILL_ERR_NO_SPACE;
        if(!will_page_pool_copy_live(&m->managed->pool,page,offset,scratch,length,false))
            rc=WILL_ERR_IO;
        else if(plan)span_copy(plan,out,scratch);
        else memcpy(out,scratch,length);
        free(scratch);
        return rc;
    }
    if(plan)span_copy(plan,out,data);
    else memcpy(out,data,length);
    return WILL_OK;
}

/* Read-only calls are safe to reissue after disconnection; a fresh call ID
 * prevents an old completion or a batched response from satisfying a new read. */
static bool fetch_peer_resume(will_wdsm_memory_t *m,fetch_t *op,uint64_t now) {
    if (!m->peer) return true;
    if (!p_online(m) || (op->peer && !connected(m,op->peer)) ||
        op->error==WILL_ERR_OFFLINE || op->error==WILL_ERR_TIMEOUT ||
        op->error==WILL_ERR_REJECTED || op->error==WILL_ERR_BUSY) {
        if (!op->peer_wait) {
            will_wcp_cancel(m->net,op->ticket);
            op->submitted=false; op->ticket=0; op->peer=0; op->peer_wait=true;
        }
        op->error=WILL_OK;
    }
    if (!op->peer_wait) return true;
    if (now<op->retry) return false;
    op->retry=p_after(now,PEER_RETRY_MS);
    will_page_id_t page; will_page_entry_t e;
    will_status_t rc=lookup(m,op->peer_ref,&page,&e);
    if (rc==WILL_ERR_OFFLINE || rc==WILL_ERR_BUSY) return false;
    if (rc==WILL_OK && !will_range_valid((will_range_t){op->peer_offset,op->peer_length},e.bytes))
        rc=WILL_ERR_INVALID;
    if (rc!=WILL_OK) { fetch_finish(m,op,rc); return false; }
    if (e.owner==m->local) {
        rc=local_fetch_copy(m,op->peer_ref,op->peer_offset,op->peer_length,
                            op->out,op->plan.count?&op->plan:NULL);
        fetch_finish(m,op,rc); return false;
    }
    if (!p_online(m) || !connected(m,e.owner)) return false;
    if (m->managed->fetch_id==UINT32_MAX) { fetch_finish(m,op,WILL_ERR_NO_SPACE); return false; }
    op->id=++m->managed->fetch_id; op->peer=e.owner; op->peer_wait=false; op->retry=now;
    fetch_header(m,op->header,page,&e,op->peer_offset,op->peer_length);
    return true;
}
static void fetch_poll(will_wdsm_memory_t *m, uint64_t now) {
    struct ownership *s = m->managed;
    unsigned start = s->fetch_cursor++ % FETCH_SLOTS;
    for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
        fetch_t *op = &s->fetches[(start + i) % FETCH_SLOTS];
        if (!op->done)
            continue;
        if (now >= op->deadline)
            fetch_finish(m, op, WILL_ERR_TIMEOUT);
        else if (!fetch_peer_resume(m,op,now)) continue;
        else if (op->error)
            fetch_finish(m, op, op->error);
        else if (!connected(m, op->peer))
            fetch_finish(m, op, WILL_ERR_OFFLINE);
        else if (!op->submitted && now >= op->retry) {
            will_page_entry_t e;
            will_status_t rc = fetch_check(m, op->header, &e);
            if (rc != WILL_OK || e.owner != op->peer)
                fetch_finish(m, op, rc == WILL_OK ? WILL_ERR_STALE : rc);
        }
    }
    for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
        unsigned index = (start + i) % FETCH_SLOTS;
        fetch_t *op = &s->fetches[index];
        if (!op->done || op->submitted || op->peer_wait || now >= op->deadline || now < op->retry)
            continue;
        unsigned indices[FETCH_SLOTS] = {index}, count = 1;
        for (unsigned j = i + 1; j < FETCH_SLOTS; ++j) {
            unsigned k = (start + j) % FETCH_SLOTS;
            fetch_t *other = &s->fetches[k];
            if (other->done && !other->submitted && !other->peer_wait && now < other->deadline &&
                now >= other->retry && other->peer == op->peer &&
                will_read_le(other->header + 12, 8) == will_read_le(op->header + 12, 8))
                indices[count++] = k;
        }
        will_wcp_status_t result = WILL_WCP_INVALID;
        if (count > 1)
            result = fetch_batch_submit(m, indices, count);
        if (result == WILL_WCP_INVALID) {
            count = 1;
            result = fetch_submit(m, op);
        }
        for (unsigned j = 0; j < count; ++j) {
            fetch_t *candidate = &s->fetches[indices[j]];
            if (result == WILL_WCP_BUSY)
                candidate->retry = now + FETCH_RETRY_MS;
            else if (result != WILL_WCP_OK)
                fetch_finish(m, candidate, result == WILL_WCP_OFFLINE ? WILL_ERR_OFFLINE :
                    result == WILL_WCP_TIMEOUT ? WILL_ERR_TIMEOUT : WILL_ERR_IO);
        }
    }
}

static will_status_t fetch_range(will_wdsm_memory_t *m, will_mem_ref_t ref, uint32_t offset,
                             void *out, uint32_t length, uint16_t timeout,
                             will_wdsm_done_t done, void *ctx, const span_plan_t *plan) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    if (!m || !out || !length || length > BATCH || !timeout || !done)
        return WILL_ERR_INVALID;
    struct ownership *s = m->managed;
    if(range_guarded(m)&&!will_page_pool_private_buffer(&s->pool,out,plan?plan->packed:length))
        return WILL_ERR_INVALID;
    if (s->stopping || s->fetch_id == UINT32_MAX)
        return WILL_ERR_BUSY;
    will_page_id_t page;
    will_page_entry_t e;
    will_status_t rc = lookup(m, ref, &page, &e);
    bool deferred=m->peer && (rc==WILL_ERR_OFFLINE || rc==WILL_ERR_BUSY);
    if (rc!=WILL_OK && !deferred) return rc;
    if (!will_range_valid((will_range_t){offset,length},deferred?WILL_POOL_PAGE_BYTES:e.bytes) ||
        !ref.generation || UINT64_MAX-memory_now(m)<timeout) return WILL_ERR_INVALID;
    if (!deferred && e.owner == m->local) {
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
        if (will_fault_pinned(m, page))
            return WILL_ERR_BUSY;
#endif
        rc=local_fetch_copy(m,ref,offset,length,out,plan);
        if (rc == WILL_OK) {
            ++s->stats.local_hits;
            done(rc, ctx);
        }
        return rc;
    }
    if (!m->peer && !connected(m, e.owner)) return WILL_ERR_OFFLINE;
    if (m->peer && (deferred || !p_online(m) || !connected(m,e.owner))) deferred=true;
    fetch_t *op = NULL;
    for (unsigned i = 0; i < FETCH_SLOTS && !op; ++i)
        if (!s->fetches[i].done)
            op = &s->fetches[i];
    if (!op)
        return WILL_ERR_BUSY;
    *op = (fetch_t){.memory = m,
                    .id = ++s->fetch_id,
                    .peer = deferred ? 0 : e.owner, .peer_wait=deferred,
                    .peer_ref=ref, .peer_offset=offset, .peer_length=length,
                    .out = out,
                    .ctx = ctx,
                    .deadline = memory_now(m) + timeout};
    if (plan)
        op->plan = *plan;
    if (!deferred) fetch_header(m, op->header, page, &e, offset, length);
    op->done = done;
    /* Coalesce submissions from the same owner turn; wake immediately even
     * for a single request, with no timer to accumulate a larger batch. */
    ownership_wake(m);
    return WILL_OK;
}

will_status_t will_mem_fetch(will_wdsm_memory_t *m, will_mem_ref_t ref, uint32_t offset,
                             void *out, uint32_t length, uint16_t timeout,
                             will_wdsm_done_t done, void *ctx) {
    return fetch_range(m, ref, offset, out, length, timeout, done, ctx, NULL);
}

will_status_t will_mem_fetchv(will_wdsm_memory_t *m, will_mem_ref_t ref,
                              const will_range_t *ranges, unsigned count, void *out,
                              uint32_t capacity, uint16_t timeout,
                              will_wdsm_done_t done, void *ctx) {
    span_plan_t plan = {0};
    will_range_t span;
    if (!span_plan(ranges, count, capacity, &span, &plan))
        return WILL_ERR_INVALID;
    return fetch_range(m, ref, span.offset, out, span.length, timeout, done, ctx, &plan);
}

static will_wcp_status_t fetch_reply_send(will_wdsm_memory_t *m, uint8_t peer,
    uint32_t transaction, const uint8_t *p, uint64_t expires, bool incoming) {
    if (m->peer && !p_online(m)) return WILL_WCP_OFFLINE;
    will_page_entry_t e;
    will_status_t rc = fetch_check(m, p, &e);
    uint8_t page = p[28];
    uint32_t offset = will_read_le(p + 29, 4), n = will_read_le(p + 33, 2);
    struct ownership *s = m->managed;
    if (rc == WILL_OK)
        rc = local(m, page, &e);
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (rc == WILL_OK && will_fault_pinned(m, page))
        rc = WILL_ERR_BUSY;
#endif
    uint8_t code = rc == WILL_OK              ? 0
                   : rc == WILL_ERR_BUSY      ? 1
                   : rc == WILL_ERR_NOT_FOUND ? 3
                                              : 2;
    size_t length = FETCH_HEADER + 1 + (code ? 0 : n);
    will_wcp_peer_limits_t limits;
    if (!will_wcp_peer_limits(m->net, peer, &limits))
        return WILL_WCP_IO;
    bool single = length <= limits.single_payload;
    will_wcp_options_t opt = {single ? WILL_WCP_P1 : WILL_WCP_P2, true, transaction};
    will_wcp_reservation_t handle;
    uint8_t *data;
    will_wcp_status_t status = will_wcp_tx_reserve(
        m->net, peer, WILL_WCP_MEM_FETCH_RESULT, length, &opt, expires, &handle, &data);
    if (status != WILL_WCP_OK)
        return status;
    memcpy(data, p, FETCH_HEADER);
    data[FETCH_HEADER] = code;
    if (!code) {
        if(range_guarded(m)){
            if(!will_page_pool_copy_live(&s->pool,page,offset,data+FETCH_HEADER+1,n,false)){
                will_wcp_tx_release(handle);
                return WILL_WCP_IO;
            }
        }else memcpy(data + FETCH_HEADER + 1, s->objects[page].ram.data + offset, n);
        s->stats.copied_bytes += n;
    }
    WST(WST_BUS,WILL_WCP_MEM_FETCH,transaction,code);
    if (will_wcp_tx_submit(handle, NULL, NULL, NULL) != WILL_WCP_OK) {
        will_wcp_tx_release(handle);
        return WILL_WCP_IO;
    }
    if (incoming && (single || (limits.secure && limits.compact)))
        will_wcp_response_queued(m->net);
    return WILL_WCP_OK;
}

/* Reserve at most one response per service pass. Round-robin starts after
 * the most recent success, not after the lowest numbered peer. */
static bool fetch_reply_poll(will_wdsm_memory_t *m, uint64_t now) {
    struct ownership *s = m->managed;
    const unsigned count = WILL_WCP_MAX_NODES * FETCH_SLOTS;
    unsigned start = s->reply_cursor;
    for (unsigned i = 0; i < count; ++i) {
        unsigned j = (start + i) % count;
        fetch_reply_t *r = &s->replies[j / FETCH_SLOTS][j % FETCH_SLOTS];
        if (!r->id)
            continue;
        uint8_t peer = (uint8_t)(1 + j / FETCH_SLOTS);
        if (now >= r->deadline || !connected(m, peer) ||
            r->epoch != will_txn_view(m->txn)->epoch[peer]) {
            r->id = 0;
            continue;
        }
        if (now < r->retry)
            continue;
        will_wcp_status_t status = fetch_reply_send(
            m, peer, r->id, r->header, r->deadline, false);
        if (status == WILL_WCP_BUSY) {
            r->retry = now + FETCH_RETRY_MS;
            continue;
        }
        r->id = 0;
        s->reply_cursor = (j + 1) % count;
        if (status == WILL_WCP_OK)
            return true;
    }
    return false;
}

static bool fetch_batch_receive(will_wdsm_memory_t *m, const will_wcp_message_t *msg) {
    if (!msg->length || !msg->transaction || !connected(m, msg->peer))
        return false;
    unsigned count = msg->data[0];
    if (count < 2 || count > FETCH_SLOTS || msg->length != 1 + count * FETCH_BATCH_ENTRY)
        return false;
    uint64_t epoch = will_txn_view(m->txn)->epoch[msg->peer], now = memory_now(m);
    fetch_reply_t *replies = m->managed->replies[msg->peer - 1];
    unsigned slots[FETCH_SLOTS], used = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = msg->data + 1 + i * FETCH_BATCH_ENTRY;
        uint32_t id = will_read_le(entry, 4);
        const uint8_t *p = entry + 4;
        unsigned n = will_read_le(p + 33, 2);
        if (!id || (!i && id != msg->transaction) || !n || n > BATCH || !will_txn_page_valid(p[28]))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (id == will_read_le(msg->data + 1 + j * FETCH_BATCH_ENTRY, 4))
                return false;
        unsigned slot = FETCH_SLOTS;
        for (unsigned j = 0; j < FETCH_SLOTS; ++j) {
            fetch_reply_t *r = &replies[j];
            if (r->id && r->epoch == epoch && r->deadline > now) {
                if (r->id == id) {
                    if (memcmp(r->header, p, FETCH_HEADER))
                        return false;
                    slot = j;
                    break;
                }
            } else if (slot == FETCH_SLOTS && !(used & (1u << j)))
                slot = j;
        }
        if (slot == FETCH_SLOTS || (used & (1u << slot)))
            return false;
        used |= 1u << slot;
        slots[i] = slot;
    }
    /* All descriptors admitted or none. Each response independently checks
     * generation, owner epoch, view and range immediately before copying. */
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = msg->data + 1 + i * FETCH_BATCH_ENTRY;
        fetch_reply_t *r = &replies[slots[i]];
        if (r->id && r->epoch == epoch && r->deadline > now)
            continue;
        *r = (fetch_reply_t){.id = will_read_le(entry, 4), .epoch = epoch,
                              .deadline = now + FETCH_REPLY_TTL_MS};
        memcpy(r->header, entry + 4, FETCH_HEADER);
    }
    ownership_wake(m);
    return true; /* Explicit request ACK; no one response confirms all calls. */
}

static bool fetch_receive(will_wdsm_memory_t *m, const will_wcp_message_t *msg) {
    if (m->peer && !p_online(m)) return false;
    if (msg->type == WILL_WCP_MEM_FETCH_BATCH)
        return fetch_batch_receive(m, msg);
    const uint8_t *p = msg->data;
    if (msg->length < FETCH_HEADER || !msg->transaction || !connected(m, msg->peer))
        return false;
    uint8_t page = p[28];
    uint32_t n = will_read_le(p + 33, 2);
    will_page_entry_t e;
    if (!n || n > BATCH || !will_txn_page_valid(page))
        return false;
    will_status_t rc = fetch_check(m, p, &e);
    struct ownership *s = m->managed;
    if (msg->type == WILL_WCP_MEM_FETCH_RESULT) {
        fetch_t *op = NULL;
        for (unsigned i = 0; i < FETCH_SLOTS && !op; ++i)
            if (s->fetches[i].done && s->fetches[i].id == msg->transaction)
                op = &s->fetches[i];
        if (!op || !op->submitted || msg->peer != op->peer)
            return true;
        if (msg->length <= FETCH_HEADER || memcmp(p, op->header, FETCH_HEADER))
            return false;
        uint8_t code = p[FETCH_HEADER];
        if (code > 3 || msg->length != FETCH_HEADER + 1 + (code ? 0 : n))
            return false;
        if (memory_now(m) >= op->deadline)
            rc = WILL_ERR_TIMEOUT;
        else if (code)
            rc = code == 1 ? WILL_ERR_BUSY : code == 2 ? WILL_ERR_STALE : WILL_ERR_NOT_FOUND;
        else if (rc == WILL_OK && e.owner != msg->peer)
            rc = WILL_ERR_STALE;
        if (rc == WILL_OK) {
            if (op->plan.count)
                span_copy(&op->plan, op->out, p + FETCH_HEADER + 1);
            else
                memcpy(op->out, p + FETCH_HEADER + 1, n);
            ++s->stats.fetch_count;
            s->stats.fetch_bytes += n;
            s->stats.copied_bytes += op->plan.count ? op->plan.packed : n;
        }
        will_wcp_confirm(m->net, op->ticket);
        if (m->peer && (rc==WILL_ERR_BUSY || rc==WILL_ERR_OFFLINE) &&
            memory_now(m)<op->deadline) {
            op->error=rc; op->retry=p_after(memory_now(m),PEER_RETRY_MS);
            ownership_wake(m);
        } else fetch_finish(m, op, rc);
        return true;
    }
    if (msg->length != FETCH_HEADER)
        return false;
    /* Small replies keep the immediate path. An idle authenticated compact
     * session may also send one immediate large reply, whose first verified
     * fragment proves delivery. Busy/competing reads still use descriptors
     * and explicit ACKs to preserve migration and peer fairness. */
    will_wcp_peer_limits_t limits;
    if (!will_wcp_peer_limits(m->net, msg->peer, &limits))
        return false;
    bool idle = true;
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i)
        if (s->moves[i].sequence)
            idle = false;
    for (unsigned i = 0; i < WILL_WCP_MAX_NODES; ++i)
        for (unsigned j = 0; j < FETCH_SLOTS; ++j)
            if (s->replies[i][j].id)
                idle = false;
    if (FETCH_HEADER + 1 + n <= limits.single_payload || rc != WILL_OK ||
        (idle && limits.secure && limits.compact)) {
        will_wcp_status_t status = fetch_reply_send(m, msg->peer, msg->transaction,
                                                  p, 0, true);
        if (status != WILL_WCP_BUSY)
            return status == WILL_WCP_OK;
    }
    fetch_reply_t *slot = NULL;
    uint64_t epoch = will_txn_view(m->txn)->epoch[msg->peer];
    uint64_t now = memory_now(m);
    for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
        fetch_reply_t *r = &s->replies[msg->peer - 1][i];
        if (r->id && r->epoch == epoch && r->deadline > now) {
            if (r->id == msg->transaction)
                return !memcmp(r->header, p, FETCH_HEADER);
        } else if (!slot)
            slot = r;
    }
    if (!slot)
        return false;
    *slot = (fetch_reply_t){.id = msg->transaction, .epoch = epoch,
                            .deadline = now + FETCH_REPLY_TTL_MS};
    memcpy(slot->header, p, FETCH_HEADER);
    ownership_wake(m);
    return true;
}

enum pin_phase {
    PIN_IDLE,
    PIN_CLAIM,
    PIN_REQUEST,
    PIN_ACQUIRING,
    PIN_READY,
    PIN_RELEASE,
    PIN_DONE
};

static void signal_pin(struct ownership *s, unsigned phase) {
#ifdef ESP_PLATFORM
    s->pin_phase = phase;
    xSemaphoreGive(s->pin_signal);
#else
    pthread_mutex_lock(&s->pin_lock);
    s->pin_phase = phase;
    pthread_cond_signal(&s->pin_signal);
    pthread_mutex_unlock(&s->pin_lock);
#endif
}

static void pin_acquired(will_status_t rc, will_page_id_t page, void *ctx) {
    will_wdsm_memory_t *m = ctx;
    struct ownership *s = m->managed;
    will_page_entry_t entry;
    if (rc == WILL_OK)
        rc = lookup(m, s->pin_ref, &page, &entry);
    if (rc == WILL_OK)
        rc = local(m, page, &entry);
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (rc == WILL_OK && will_fault_pinned(m, page))
        rc = WILL_ERR_BUSY;
#endif
    if (rc == WILL_OK && s->pooled)
        rc = writable(m);
    if (rc == WILL_OK) {
        s->pin_page = page;
        s->pinned = true;
        if (s->pooled) will_page_pool_dirty(&s->pool, page);
#ifdef CONFIG_WILL_PMA_BUDDY
        if (s->window.storage) will_pma_pin(page,true);
#endif
    }
    s->pin_result = rc;
    signal_pin(s, PIN_READY);
}

static void pin_poll(will_wdsm_memory_t *m) {
    struct ownership *s = m->managed;
    if (s->pin_phase == PIN_REQUEST) {
        s->pin_phase = PIN_ACQUIRING;
        will_status_t rc = will_mem_acquire(m, s->pin_ref, s->pin_timeout, pin_acquired, m);
        if (rc != WILL_OK)
            pin_acquired(rc, 0, m);
    } else if (s->pin_phase == PIN_RELEASE) {
#ifdef CONFIG_WILL_PMA_BUDDY
        if (s->window.storage) will_pma_pin(s->pin_page,false);
#endif
        s->pinned = false;
        signal_pin(s, PIN_DONE);
    }
}

static void wait_pin(will_wdsm_memory_t *m, unsigned phase) {
    struct ownership *s = m->managed;
    ownership_wake(m);
#ifdef ESP_PLATFORM
    do {
        while (xSemaphoreTake(s->pin_signal, portMAX_DELAY) != pdTRUE) {}
    } while (s->pin_phase != phase);
#else
    pthread_mutex_lock(&s->pin_lock);
    while (s->pin_phase != phase)
        pthread_cond_wait(&s->pin_signal, &s->pin_lock);
    pthread_mutex_unlock(&s->pin_lock);
#endif
}

will_status_t will_vmem_run_pinned(will_wdsm_memory_t *m, will_mem_ref_t ref, uint16_t timeout,
                                   will_vmem_body_t body, void *ctx) {
    if (!m || !m->managed || !timeout || !body)
        return WILL_ERR_INVALID;
    if (m->peer) return WILL_ERR_UNSUPPORTED; /* escaped worker pointer cannot be revoked on lease expiry */
    struct ownership *s = m->managed;
#ifdef ESP_PLATFORM
    if (xPortInIsrContext() || !xPortCanYield() || xTaskGetCurrentTaskHandle() == s->service)
#else
    if (pthread_equal(pthread_self(), s->service))
#endif
        return WILL_ERR_INVALID;
    unsigned idle = PIN_IDLE;
    if (!atomic_compare_exchange_strong(&s->pin_phase, &idle, PIN_CLAIM))
        return WILL_ERR_BUSY;
    s->pin_ref = ref;
    s->pin_timeout = timeout;
    s->pin_phase = PIN_REQUEST;
    wait_pin(m, PIN_READY);
    will_status_t rc = s->pin_result;
    if (rc == WILL_OK)
        body(application_ptr(s, s->pin_page), s->objects[s->pin_page].ram.size, ctx);
    s->pin_phase = PIN_RELEASE;
    wait_pin(m, PIN_DONE);
    s->pin_phase = PIN_IDLE;
    return rc;
}

uint64_t will_wdsm_deadline_ms(const will_wdsm_memory_t *m) {
    if (!m)
        return UINT64_MAX;
    const struct ownership *o = m->managed;
    if (o->pin_phase == PIN_REQUEST || o->pin_phase == PIN_RELEASE)
        return 0;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (will_fault_ready(m))
        return 0;
#endif
    uint64_t due = o->scrub_depth ? o->scrub_due : UINT64_MAX;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    uint64_t fault_due=will_fault_deadline(m);
    if(fault_due<due)due=fault_due;
#endif
    if (m->peer && p_due(m)<due) due=p_due(m);
    for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
        const fetch_t *op = &o->fetches[i];
        if (!op->done)
            continue;
        if (!op->peer_wait && (op->error || !connected(m, op->peer)))
            return 0;
        if (op->deadline < due)
            due = op->deadline;
        if (!op->submitted && op->retry < due)
            due = op->retry;
    }
    for (unsigned peer = 1; peer <= WILL_WCP_MAX_NODES; ++peer)
        for (unsigned i = 0; i < FETCH_SLOTS; ++i) {
            const fetch_reply_t *r = &o->replies[peer - 1][i];
            if (!r->id)
                continue;
            if (!connected(m, peer) || r->epoch != will_txn_view(m->txn)->epoch[peer])
                return 0;
            if (r->deadline < due)
                due = r->deadline;
            if (r->retry < due)
                due = r->retry;
        }
    uint8_t leader = memory_leader(m);
    uint64_t now = memory_now(m);
    for (unsigned i = 0; i < WILL_TXN_MAX_IN_FLIGHT; ++i) {
        const move_t *x = &o->moves[i];
        if (x->ticket || !pending(m, x))
            continue;
        bool report = m->local != leader &&
            (m->local == x->source || m->local == x->next.owner);
        if (x->failed) {
            if (report && !x->told && x->retry < due)
                due = x->retry;
            continue;
        }
        bool ready = report && m->local == x->next.owner && x->ready && !x->reported;
        bool push = m->local == x->source && x->offset < x->next.bytes &&
            (x->authorized || will_txn_combined(m->txn, x->sequence, NULL));
        if ((ready || push) && x->retry < due && now < x->deadline &&
            x->retry < x->deadline)
            due = x->retry;
        if (report && x->deadline < due)
            due = x->deadline;
    }
    return due;
}
