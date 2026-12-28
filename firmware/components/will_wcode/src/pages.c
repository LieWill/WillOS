#include "willos/wcode/pages.h"
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "willos/idf_crypto.h"
#else
#include <openssl/evp.h>
#include <time.h>
#endif
enum {
    PAGE = WILL_CODE_SIZE,
    N = WILL_CODE_SLOTS,
    SECTOR = 4096,
    MAGIC = 0x32435057
};
typedef struct {
    uint32_t id, base, abi, length, wear;
    uint8_t hash[32], layout[32];
} record_t;
typedef struct {
    uint32_t magic, seq;
    record_t slot[N];
    uint32_t crc;
} index_t;
_Static_assert(sizeof(index_t) < SECTOR, "index overflow");
typedef struct {
    bool verified, mapped, referenced, hot;
    unsigned pins;
    uint64_t age;
} live_t;
struct will_code_space {
    const will_code_manifest_t *manifest;
    will_code_backend_t io;
    index_t index;
    live_t live[N];
    uint32_t history[N - 1];
    unsigned ghost, hand, mapped;
    uint32_t preferred;
    uint64_t clock;
    will_code_stats_t stats;
    will_code_write_options_t options;
    uint8_t *bounce;
    uint16_t durable_used; /* Before manifest filtering or digest rejection. */
    bool durable_known, preerase_active, preerase_attempted;
    uint8_t preerase_slot, preerase_progress;
    uint32_t preerase_seq;
    uint8_t buffer[8192];
};
static uint64_t now_us(void) {
#ifdef ESP_PLATFORM
    return (uint64_t)esp_timer_get_time();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}
static uint32_t checksum(const index_t *idx) {
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(0, (const uint8_t *)idx, offsetof(index_t, crc));
#else
    uint32_t c = ~0u;
    for (size_t i = 0; i < offsetof(index_t, crc); i++) {
        c ^= ((const uint8_t *)idx)[i];
        for (int b = 0; b < 8; b++)
            c = (c >> 1) ^ (0xedb88320u & -(c & 1));
    }
    return ~c;
#endif
}
const will_code_page_t *will_wcode_lookup(const will_code_manifest_t *m,
                                          uintptr_t pc) {
    if (m)
        for (unsigned i = 0; i < m->count; i++) {
            const will_code_unit_t *u = &m->pages[i].unit;
            if (pc >= u->logical_address &&
                pc - u->logical_address < u->byte_size)
                return m->pages + i;
        }
    return NULL;
}
will_status_t will_wcode_resolve(const will_code_manifest_t *m, uint32_t id,
                                 uint32_t v, uintptr_t *out) {
    if (!m || !out)
        return WILL_ERR_INVALID;
    for (unsigned i = 0; i < m->functions; i++) {
        const will_code_entry_t *e = m->entries + i;
        if (e->id != id)
            continue;
        if (e->version != v)
            return WILL_ERR_STALE;
        for (unsigned j = 0; j < m->count; j++) {
            const will_code_unit_t *u = &m->pages[j].unit;
            if (e->page_id == u->id && e->offset < u->byte_size &&
                !(e->offset & 1)) {
                *out = u->logical_address + e->offset;
                return WILL_OK;
            }
        }
    }
    return WILL_ERR_NOT_FOUND;
}
static bool matches(const record_t *r, const will_code_page_t *p) {
    return p && r->id == p->unit.id && r->base == p->unit.logical_address &&
           r->abi == p->unit.abi && r->length == p->unit.byte_size &&
           !memcmp(r->hash, p->unit.sha256, 32) &&
           !memcmp(r->layout, p->layout, 32);
}
will_status_t will_wcode_manifest_validate(const will_code_manifest_t *m) {
    if (!m || !m->count || m->count > 32 || !m->pages || m->functions > 64 ||
        (m->functions && !m->entries))
        return WILL_ERR_INVALID;
    for (unsigned i = 0; i < m->count; i++) {
        const will_code_unit_t *u = &m->pages[i].unit;
        if (!u->id || !u->version || u->abi != 1 || !u->provider ||
            u->provider > 8 || !u->byte_size || u->byte_size > PAGE ||
            u->logical_address % PAGE ||
            u->logical_address - WILL_CODE_BASE >= 32 * PAGE)
            return WILL_ERR_INVALID;
        for (unsigned j = 0; j < i; j++)
            if (m->pages[j].unit.id == u->id ||
                m->pages[j].unit.logical_address == u->logical_address)
                return WILL_ERR_INVALID;
    }
    for (unsigned i = 0; i < m->functions; i++) {
        uintptr_t pc;
        const will_code_entry_t *e = m->entries + i;
        if (!e->id || !e->version ||
            will_wcode_resolve(m, e->id, e->version, &pc))
            return WILL_ERR_INVALID;
        for (unsigned j = 0; j < i; j++)
            if (m->entries[j].id == e->id)
                return WILL_ERR_INVALID;
    }
    return WILL_OK;
}
will_code_space_t *will_wcode_open(const will_code_manifest_t *m,
                                   will_code_backend_t io) {
    if (will_wcode_manifest_validate(m) != WILL_OK || !io.read || !io.write ||
        !io.erase || (io.mappings && (!io.map_rx || !io.unmap)))
        return NULL;
    will_code_space_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->manifest = m;
    s->io = io;
    index_t idx;
    for (unsigned i = 0; i < 16; i++) {
        if (!io.read(io.ctx, i * SECTOR, &idx, sizeof idx)) {
            free(s);
            return NULL;
        }
        if (idx.magic == MAGIC && idx.seq % 16 == i && idx.seq > s->index.seq &&
            idx.crc == checksum(&idx))
            s->index = idx;
    }
    s->durable_known = true;
    for (unsigned i = 0; i < N; i++) {
        record_t *r = s->index.slot + i;
        if (r->id) s->durable_used |= UINT16_C(1) << i;
        if (!matches(r, will_wcode_lookup(m, r->base)))
            r->id = 0;
        else {
            s->live[i].age = ++s->clock;
            s->stats.recovered++;
        }
    }
    return s;
}
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
typedef psa_hash_operation_t page_digest_t;
#elif defined(ESP_PLATFORM)
typedef mbedtls_sha256_context page_digest_t;
#else
typedef EVP_MD_CTX *page_digest_t;
#endif

static bool digest_begin(page_digest_t *h) {
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
    const page_digest_t initial = PSA_HASH_OPERATION_INIT;
    *h = initial;
    return psa_crypto_init() == PSA_SUCCESS &&
           psa_hash_setup(h, PSA_ALG_SHA_256) == PSA_SUCCESS;
#elif defined(ESP_PLATFORM)
    mbedtls_sha256_init(h);
    return !mbedtls_sha256_starts(h, 0);
#else
    *h = EVP_MD_CTX_new();
    return *h && EVP_DigestInit_ex(*h, EVP_sha256(), NULL);
#endif
}

static bool digest_update(page_digest_t *h, const void *bytes, size_t size) {
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
    return psa_hash_update(h, bytes, size) == PSA_SUCCESS;
#elif defined(ESP_PLATFORM)
    return !mbedtls_sha256_update(h, bytes, size);
#else
    return EVP_DigestUpdate(*h, bytes, size);
#endif
}

static bool digest_matches(page_digest_t *h, const uint8_t *expected, bool ok) {
    uint8_t hash[32];
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
    size_t written;
    ok = ok &&
         psa_hash_finish(h, hash, sizeof hash, &written) == PSA_SUCCESS &&
         written == sizeof hash;
    psa_hash_abort(h);
#elif defined(ESP_PLATFORM)
    ok = ok && !mbedtls_sha256_finish(h, hash);
    mbedtls_sha256_free(h);
#else
    ok = ok && EVP_DigestFinal_ex(*h, hash, NULL);
    EVP_MD_CTX_free(*h);
#endif
    return ok && !memcmp(hash, expected, sizeof hash);
}

bool will_wcode_page_matches_digest(const will_code_page_t *p,
                                    const void *bytes, size_t size) {
    if (!p || !bytes || !size || size > PAGE || size != p->unit.byte_size)
        return false;
    static const uint8_t zeroes[1024];
    page_digest_t hash;
    bool ok = digest_begin(&hash) && digest_update(&hash, bytes, size);
    while (ok && size < PAGE) {
        size_t length = PAGE - size;
        if (length > sizeof zeroes)
            length = sizeof zeroes;
        ok = digest_update(&hash, zeroes, length);
        size += length;
    }
    return digest_matches(&hash, p->unit.sha256, ok);
}

static bool verify(will_code_space_t *s, unsigned slot,
                   const uint8_t *expected) {
    page_digest_t hash;
    bool ok = digest_begin(&hash);
    for (unsigned k = 0; ok && k < PAGE; k += sizeof s->buffer)
        ok = s->io.read(s->io.ctx, (slot + 1) * PAGE + k, s->buffer,
                        sizeof s->buffer) &&
             digest_update(&hash, s->buffer, sizeof s->buffer);
    return digest_matches(&hash, expected, ok);
}
static bool detach(will_code_space_t *s, unsigned i) {
    live_t *l = s->live + i;
    if (l->pins)
        return false;
    if (!l->mapped)
        return true;
    if (!s->io.unmap(s->io.ctx, s->index.slot[i].base))
        return false;
    l->mapped = false;
    s->mapped--;
    s->stats.unmaps++;
    return true;
}
void will_wcode_preerase_discard(will_code_space_t *s) {
    if (!s || !s->preerase_active) return;
    s->preerase_active = false;
    s->preerase_progress = 0;
    s->stats.preerase_discarded++;
}
static bool durable_free(const will_code_space_t *s, unsigned i) {
    return s->durable_known && i < N && !(s->durable_used & (UINT16_C(1) << i)) &&
           !s->index.slot[i].id && !s->live[i].pins && !s->live[i].mapped;
}
static bool preerase_matches(const will_code_space_t *s, unsigned i) {
    return s->preerase_active && s->preerase_seq == s->index.seq &&
           s->preerase_slot == i && durable_free(s, i);
}
will_status_t will_wcode_configure_io(will_code_space_t *s,
                                     const will_code_write_options_t *options) {
    if (!s) return WILL_ERR_INVALID;
    will_code_write_options_t next = options ? *options : (will_code_write_options_t){0};
    if ((next.write_quantum & 3u) || next.write_quantum > sizeof s->buffer ||
        (next.bounce_bytes & 3u) || next.bounce_bytes > 1024)
        return WILL_ERR_INVALID;
    if (!next.preerase) will_wcode_preerase_discard(s);
    s->options = next;
    return WILL_OK;
}
will_status_t will_wcode_preerase_step(will_code_space_t *s, bool demand,
                                      bool idle, bool pressure) {
    if (!s) return WILL_ERR_INVALID;
    if (!demand || !s->options.preerase) {
        will_wcode_preerase_discard(s);
        return WILL_ERR_BUSY;
    }
    if (!idle || pressure || !s->durable_known) return WILL_ERR_BUSY;
    if (s->preerase_active && !preerase_matches(s, s->preerase_slot))
        will_wcode_preerase_discard(s);
    if (!s->preerase_active) {
        /* One attempt per accepted index sequence, including failures. */
        if (s->preerase_attempted) return WILL_ERR_BUSY;
        int target = -1;
        for (unsigned i = 0; i < N; ++i)
            if (durable_free(s, i) && (target < 0 ||
                s->index.slot[i].wear < s->index.slot[target].wear))
                target = i;
        if (target < 0) return WILL_ERR_NO_SPACE;
        s->preerase_active = s->preerase_attempted = true;
        s->preerase_seq = s->index.seq;
        s->preerase_slot = target;
        s->preerase_progress = 0;
    }
    if (s->preerase_progress == PAGE / SECTOR) return WILL_ERR_BUSY;
    unsigned offset = (s->preerase_slot + 1u) * PAGE +
                      s->preerase_progress * SECTOR;
    uint64_t start = now_us();
    bool ok = s->io.erase(s->io.ctx, offset, SECTOR);
    s->stats.preerase_us += now_us() - start;
    if (!ok) {
        s->stats.preerase_failed++;
        will_wcode_preerase_discard(s);
        return WILL_ERR_IO;
    }
    s->stats.preerase_units++;
    if (++s->preerase_progress == PAGE / SECTOR)
        s->stats.preerase_prepared++;
    return WILL_OK;
}
static bool commit(will_code_space_t *s, index_t *next) {
    will_wcode_preerase_discard(s);
    if (!s->durable_known || next->seq == UINT32_MAX)
        return false;
    next->magic = MAGIC;
    unsigned at = (++next->seq % 16) * SECTOR;
    next->crc = checksum(next);
    will_code_backend_t *b = &s->io;
    if (!b->erase(b->ctx, at, SECTOR) ||
        !b->write(b->ctx, at, next, offsetof(index_t, crc)) ||
        !b->write(b->ctx, at + offsetof(index_t, crc), &next->crc, 4)) {
        /* A failing backend may have persisted a partial or full CRC.
         * Fence mutation until reopen chooses the actual durable index. */
        s->durable_known = false;
        return false;
    }
    s->index = *next;
    s->durable_used = 0;
    for (unsigned i = 0; i < N; ++i)
        if (next->slot[i].id) s->durable_used |= UINT16_C(1) << i;
    s->preerase_attempted = false;
    return true;
}
static void touch(will_code_space_t *s, unsigned i, bool repeat) {
    live_t *l = s->live + i;
    if (!repeat)
        for (unsigned j = 0; j < N - 1; j++)
            if (s->history[j] == s->index.slot[i].id)
                repeat = true;
    l->hot |= repeat;
    l->referenced = true;
    l->age = ++s->clock;
    int oldest = -1, count = 0;
    for (int j = 0; j < N; j++)
        if (s->live[j].hot) {
            count++;
            if (oldest < 0 || s->live[j].age < s->live[oldest].age)
                oldest = j;
        }
    if (count > 10)
        s->live[oldest].hot = false;
}
void will_wcode_prefer(will_code_space_t *s, uint32_t mask) {
    if (s)
        s->preferred = mask;
}
static unsigned rank_slot(const will_code_space_t *s, unsigned i) {
    unsigned page = (s->index.slot[i].base - WILL_CODE_BASE) / PAGE;
    return 2 * ((s->preferred >> page) & 1u) + s->live[i].hot;
}
/* Flash mutation happens only on the loader task. Each accepted begin
 * is drained before its buffer can be reused or released. */
static bool erase_data(will_code_space_t *s, unsigned base) {
    unsigned slot = base / PAGE - 1u;
    if (preerase_matches(s, slot) && s->preerase_progress == PAGE / SECTOR) {
        s->preerase_active = false;
        s->preerase_progress = 0;
        s->stats.preerase_used++;
        return true;
    }
    will_wcode_preerase_discard(s);
    uint64_t started = now_us();
    bool ok = s->io.erase(s->io.ctx, base, PAGE);
    s->stats.erase_us += now_us() - started;
    if (ok) s->stats.erases++;
    return ok;
}
static void begin_bounce(will_code_space_t *s) {
    if (!s->options.bounce_bytes) return;
#ifdef ESP_PLATFORM
    if (esp_ptr_in_dram(s->buffer)) return;
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    unsigned n = s->options.bounce_bytes;
    /* Preserve critical internal reserves, including the largest block. */
    if (heap_caps_get_free_size(caps) >= n + 4096 &&
        heap_caps_get_largest_free_block(caps) >= n + 4096)
        s->bounce = heap_caps_malloc(n, caps);
    if (s->bounce && (!esp_ptr_in_dram(s->bounce) || ((uintptr_t)s->bounce & 3u))) {
        free(s->bounce);
        s->bounce = NULL;
    }
#else
    s->bounce = malloc(s->options.bounce_bytes);
#endif
    if (!s->bounce) s->stats.bounce_fallbacks++;
}
static bool write_data(will_code_space_t *s, unsigned position,
                       const uint8_t *buf, unsigned length) {
    while (length) {
        unsigned n = length;
        if (s->options.write_quantum) {
            unsigned room = s->options.write_quantum -
                            position % s->options.write_quantum;
            if (n > room) n = room;
        }
        const uint8_t *source = buf;
        if (s->bounce) {
            if (n > s->options.bounce_bytes) n = s->options.bounce_bytes;
            memcpy(s->bounce, buf, n);
            s->stats.bounce_bytes += n;
            source = s->bounce;
        }
        s->stats.program_calls++;
        s->stats.program_bytes += n;
#ifdef ESP_PLATFORM
        if (esp_ptr_in_dram(source)) s->stats.program_internal_bytes += n;
        else if (esp_ptr_external_ram(source)) s->stats.program_external_bytes += n;
        else
#endif
            s->stats.program_unknown_bytes += n;
        uint64_t started = now_us();
        bool ok = s->io.write(s->io.ctx, position, source, n);
        uint64_t elapsed = now_us() - started;
        s->stats.program_us += elapsed;
        s->stats.write_us += elapsed;
        if (!ok) return false;
        s->stats.writes++;
        position += n;
        buf += n;
        length -= n;
    }
    return true;
}
typedef struct { uint64_t started, accepted; } pull_time_t;
static will_status_t begin_pull(will_code_space_t *s,
                                const will_code_pull_async_t *a, void *ctx,
                                const will_code_page_t *p, unsigned offset,
                                uint8_t *dst, unsigned n, pull_time_t *t) {
    t->started = now_us();
    will_status_t rc = a->begin(ctx, p, offset, dst, n);
    t->accepted = now_us();
    s->stats.pull_wait_us += t->accepted - t->started;
    if (rc) s->stats.pull_us += t->accepted - t->started;
    return rc;
}
static will_status_t finish_pull(will_code_space_t *s,
                                 const will_code_pull_async_t *a, void *ctx,
                                 unsigned n, const pull_time_t *t) {
    uint64_t wait = now_us();
    s->stats.pipeline_window_us += wait - t->accepted;
    will_status_t rc = a->finish(ctx);
    uint64_t end = now_us();
    s->stats.pull_wait_us += end - wait;
    s->stats.pull_us += end - t->started;
    if (!rc) s->stats.bytes += n;
    return rc;
}
static bool plan_valid(const will_code_pull_plan_t *plan, unsigned bytes) {
    if (!plan || !plan->batch || plan->batch > 8192 || !bytes || bytes > PAGE)
        return false;
    if (!plan->requests) return plan->tail == 0;
    return bytes == PAGE && plan->batch == 7188 && plan->tail == 8032 &&
           plan->requests == 9;
}
will_code_pull_plan_t will_wcode_plan_page(unsigned bytes, unsigned max_batch,
    unsigned single_payload, unsigned stride, unsigned rpc_hdr, bool enable) {
    will_code_pull_plan_t plan = {.batch = max_batch <= 8192 ? max_batch : 0};
    /* Only the measured v8 secure 1470-byte compact geometry. Eight
     * five-fragment chunks plus a six-fragment tail; no extra RPC. */
    if (enable && bytes == PAGE && max_batch == 8184 &&
        single_payload == 1442 && stride == 1438 && rpc_hdr == 1)
        plan = (will_code_pull_plan_t){.batch=7188, .tail=8032, .requests=9};
    return plan;
}
unsigned will_wcode_plan_length(const will_code_pull_plan_t *plan,
                                unsigned bytes, unsigned offset) {
    if (!plan_valid(plan, bytes) || offset >= bytes) return 0;
    if (plan->requests) {
        unsigned tail_at = plan->batch * (plan->requests - 1u);
        if (offset == tail_at) return plan->tail;
        if (offset > tail_at || offset % plan->batch) return 0;
        return plan->batch;
    }
    unsigned remaining = bytes - offset;
    return remaining <= plan->batch ? remaining : plan->batch;
}

static will_status_t stream_async(will_code_space_t *s, const will_code_page_t *p,
                                 const will_code_pull_async_t *a, void *ctx,
                                 const will_code_pull_plan_t *plan,
                                 unsigned base, uint8_t *second) {
    uint8_t *current = s->buffer;
    /* Keep writes on the existing buffer. The extra PSRAM buffer is only
     * a destination; copying back after finish avoids slow Flash-driver
     * external-memory bounce writes and never races a network producer. */
    uint8_t *next = second;
    unsigned amount = will_wcode_plan_length(plan, p->unit.byte_size, 0);
    unsigned written = 0, received = amount;
    pull_time_t t;
    will_status_t rc = begin_pull(s, a, ctx, p, 0, current, amount, &t);
    if (rc) return rc;
    rc = finish_pull(s, a, ctx, amount, &t);
    if (rc) return rc;  /* An offline miss must not consume an erase. */
    /* Erasing the fresh 64 KiB slot can keep Flash/cache busy for longer
     * than an RPC window. Start the next request after the erase, overlap
     * with each data write instead. */
    if (!erase_data(s, base)) return WILL_ERR_IO;
    while (written < PAGE) {
        unsigned upcoming = will_wcode_plan_length(plan, p->unit.byte_size, received);
        if (!upcoming && received < p->unit.byte_size) return WILL_ERR_INVALID;
        if (upcoming) {
            rc = begin_pull(s, a, ctx, p, received, next, upcoming, &t);
            if (rc) return rc;
        }
        unsigned length = (amount + 3u) & ~3u;
        if (length > amount) memset(current + amount, 0, length - amount);
        bool ok = write_data(s, base + written, current, length);
        /* Drain even on I/O failure: the network task still owns next. */
        if (upcoming) rc = finish_pull(s, a, ctx, upcoming, &t);
        if (!ok) return WILL_ERR_IO;
        if (rc) return rc;
        written += length;
        if (!upcoming) break;
        received += upcoming;
        amount = upcoming;
        memcpy(current, next, amount);
    }
    /* SHA covers the entire zero-padded page, not only wire bytes. */
    memset(current, 0, sizeof s->buffer);
    while (written < PAGE) {
        unsigned n = PAGE - written;
        if (n > sizeof s->buffer) n = sizeof s->buffer;
        if (!write_data(s, base + written, current, n)) return WILL_ERR_IO;
        written += n;
    }
    return WILL_OK;
}
static uint8_t *pipeline_buffer(size_t bytes) {
#ifdef ESP_PLATFORM
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}
static will_status_t install(will_code_space_t *s, const will_code_page_t *p,
                             will_code_pull_t pull, void *ctx, const will_code_pull_plan_t *plan,
                             const will_code_pull_async_t *async_pull, int *out) {
    unsigned batch = plan->batch;
    if (!s->durable_known) return WILL_ERR_IO;
    int target = -1, victim = -1, used = 0;
    index_t next = s->index;
    for (int i = 0; i < N; i++) {
        if (!next.slot[i].id) {
            if (durable_free(s, i) &&
                (target < 0 || next.slot[i].wear < next.slot[target].wear))
                target = i;
            continue;
        }
        used++;
        live_t *l = s->live + i;
        if (l->pins)
            continue;
        if (victim < 0 || rank_slot(s, i) < rank_slot(s, victim) ||
            (rank_slot(s, i) == rank_slot(s, victim) &&
             l->age < s->live[victim].age))
            victim = i;
    }
    if (preerase_matches(s, s->preerase_slot) &&
        s->preerase_progress == PAGE / SECTOR)
        target = s->preerase_slot;
    if (target < 0 || (used >= N - 1 && victim < 0))
        return WILL_ERR_NO_SPACE;
    unsigned base = (target + 1) * PAGE;
    uint8_t *second = NULL;
    if (async_pull && async_pull->begin && async_pull->finish &&
        !(batch & 3u) && p->unit.byte_size > batch)
        second = pipeline_buffer(sizeof s->buffer);
    bool pipelined = second != NULL;
    if (pipelined) {
        will_status_t rc = stream_async(s, p, async_pull, ctx, plan, base, second);
        free(second);
        if (rc) return rc;
    } else {
        if (async_pull) s->stats.pipeline_fallbacks++;
        if (!pull) return WILL_ERR_OFFLINE;
        unsigned received = 0, written = 0, pending = 0;
        bool erased = false;
        while (written < PAGE) {
            if (received < p->unit.byte_size) {
                unsigned n = will_wcode_plan_length(plan, p->unit.byte_size, received);
                if (!n) return WILL_ERR_INVALID;
                if (n > sizeof s->buffer - pending) {
                    /* Fixed plans retain coalescing behavior. The selected
                     * fragment-aligned shape never splits a planned pull. */
                    if (plan->requests) return WILL_ERR_INVALID;
                    n = sizeof s->buffer - pending;
                }
                uint64_t started = now_us();
                will_status_t rc = pull(ctx, p, received, s->buffer + pending, n);
                uint64_t elapsed = now_us() - started;
                s->stats.pull_us += elapsed;
                s->stats.pull_wait_us += elapsed;
                if (rc) return rc;
                s->stats.bytes += n;
                received += n;
                pending += n;
            } else {
                unsigned n = PAGE - written - pending;
                if (n > sizeof s->buffer - pending) n = sizeof s->buffer - pending;
                memset(s->buffer + pending, 0, n);
                pending += n;
            }
            /* Fill the buffer where possible; flush before the next full pull
             * would be split across it. Final padding fills the remaining page. */
            unsigned remaining = p->unit.byte_size - received;
            unsigned next = will_wcode_plan_length(plan, p->unit.byte_size, received);
            if (remaining && next <= sizeof s->buffer - pending)
                continue;
            if (!remaining && pending < sizeof s->buffer &&
                written + pending < PAGE)
                continue;
            if (!erased) {
                if (!erase_data(s, base)) return WILL_ERR_IO;
                erased = true;
            }
            unsigned n = pending & ~3u;
            if (n) {
                if (!write_data(s, base + written, s->buffer, n))
                    return WILL_ERR_IO;
                written += n;
                pending -= n;
                memmove(s->buffer, s->buffer + n, pending);
            }
        }
    }
    uint64_t started = now_us();
    bool verified = verify(s, target, p->unit.sha256);
    s->stats.verify_us += now_us() - started;
    if (!verified) {
        s->stats.corrupt++;
        return WILL_ERR_REJECTED;
    }
    record_t *r = next.slot + target;
    r->id = p->unit.id;
    r->base = p->unit.logical_address;
    r->length = p->unit.byte_size;
    r->abi = p->unit.abi;
    r->wear++;
    memcpy(r->hash, p->unit.sha256, 32);
    memcpy(r->layout, p->layout, 32);
    if (used >= N - 1) {
        if (!detach(s, victim))
            return WILL_ERR_IO;
        next.slot[victim].id = 0;
    }
    started = now_us();
    bool committed = commit(s, &next);
    s->stats.commit_us += now_us() - started;
    if (!committed)
        return WILL_ERR_IO;
    if (used >= N - 1) {
        s->history[s->ghost++ % (N - 1)] =
            will_wcode_lookup(s->manifest, next.slot[victim].base)->unit.id;
        s->live[victim] = (live_t){0};
        s->stats.evictions++;
    }
    s->live[target] = (live_t){.verified = true};
    s->stats.downloads++;
    if (pipelined) s->stats.pipeline_pages++;
    *out = target;
    return WILL_OK;
}
will_status_t will_wcode_acquire_page(will_code_space_t *s, uintptr_t pc,
                                      will_code_pull_t pull, void *ctx,
                                      unsigned batch) {
    return will_wcode_acquire_page_async(s, pc, pull, ctx, batch, NULL);
}
will_status_t will_wcode_acquire_page_async(will_code_space_t *s, uintptr_t pc,
                                            will_code_pull_t pull, void *ctx,
                                            unsigned batch,
                                            const will_code_pull_async_t *async_pull) {
    const will_code_pull_plan_t plan = {.batch = batch};
    return will_wcode_acquire_page_planned(s, pc, pull, ctx, &plan, async_pull);
}
will_status_t will_wcode_acquire_page_planned(will_code_space_t *s, uintptr_t pc,
    will_code_pull_t pull, void *ctx, const will_code_pull_plan_t *plan,
    const will_code_pull_async_t *async_pull) {
    if (!s || !plan || !plan->batch || plan->batch > sizeof s->buffer)
        return WILL_ERR_INVALID;
    const will_code_page_t *p = will_wcode_lookup(s->manifest, pc);
    if (!p)
        return WILL_ERR_NOT_FOUND;
    if (!plan_valid(plan, p->unit.byte_size)) return WILL_ERR_INVALID;
    int i;
    for (i = 0; i < N; i++)
        if (matches(s->index.slot + i, p))
            break;
    if (i < N && !s->live[i].verified) {
        uint64_t started = now_us();
        bool verified = verify(s, i, p->unit.sha256);
        s->stats.verify_us += now_us() - started;
        if (!verified) {
            s->stats.corrupt++;
            will_wcode_preerase_discard(s);
            s->index.slot[i].id = 0;
            s->live[i] = (live_t){0};
            i = N;
        } else
            s->live[i].verified = true;
    }
    bool repeat = i < N;
    if (!repeat) {
        begin_bounce(s);
        will_status_t rc = install(s, p, pull, ctx, plan, async_pull, &i);
        free(s->bounce);
        s->bounce = NULL;
        if (rc)
            return rc;
    }
    live_t *l = s->live + i;
    if (l->mapped)
        s->stats.mapping_hits++;
    else if (s->io.mappings) {
        s->stats.faults++;
        if (repeat)
            s->stats.flash_hits++;
        for (int k = 0; s->mapped >= s->io.mappings && k < 2 * N; k++) {
            unsigned j = s->hand++ % N;
            live_t *v = s->live + j;
            if (!v->mapped || v->pins)
                continue;
            if (v->referenced)
                v->referenced = false;
            else if (!detach(s, j))
                return WILL_ERR_IO;
        }
        if (s->mapped >= s->io.mappings)
            return WILL_ERR_NO_SPACE;
        uint64_t started = now_us();
        bool mapped = s->io.map_rx(s->io.ctx, (i + 1) * PAGE, p->unit.logical_address);
        s->stats.map_us += now_us() - started;
        if (!mapped)
            return WILL_ERR_IO;
        l->mapped = true;
        s->mapped++;
    }
    touch(s, i, repeat);
    l->pins++;
    return WILL_OK;
}
will_status_t will_wcode_release_page(will_code_space_t *s, uintptr_t pc) {
    const will_code_page_t *p = s ? will_wcode_lookup(s->manifest, pc) : NULL;
    for (int i = 0; p && i < N; i++)
        if (matches(s->index.slot + i, p) && s->live[i].pins) {
            s->live[i].pins--;
            return WILL_OK;
        }
    return WILL_ERR_INVALID;
}
will_status_t will_wcode_evict_page(will_code_space_t *s, uint32_t id) {
    if (s && !s->durable_known) return WILL_ERR_IO;
    for (int i = 0; s && id && i < N; i++)
        if (s->index.slot[i].id == id) {
            if (!detach(s, i))
                return WILL_ERR_BUSY;
            index_t next = s->index;
            next.slot[i].id = 0;
            if (!commit(s, &next))
                return WILL_ERR_IO;
            s->live[i] = (live_t){0};
            s->stats.evictions++;
            return WILL_OK;
        }
    return WILL_ERR_NOT_FOUND;
}
will_status_t will_wcode_close(will_code_space_t *s) {
    if (!s)
        return WILL_ERR_INVALID;
    for (int i = 0; i < N; i++)
        if (s->live[i].pins)
            return WILL_ERR_BUSY;
    for (int i = 0; i < N; i++)
        if (!detach(s, i))
            return WILL_ERR_IO;
    free(s);
    return WILL_OK;
}
will_code_stats_t will_wcode_stats(const will_code_space_t *s) {
    return s->stats;
}
will_status_t will_wcode_unmap_idle(will_code_space_t *s) {
    if (!s)
        return WILL_ERR_INVALID;
    for (int i = 0; i < N; i++)
        if (!s->live[i].pins && !detach(s, i))
            return WILL_ERR_IO;
    return WILL_OK;
}

unsigned will_wcode_pin_mapped(will_code_space_t *s, uintptr_t *held,
                               unsigned capacity) {
    if (!s || !held || capacity < s->mapped)
        abort();
    unsigned n = 0;
    for (int i = 0; i < N; ++i) {
        if (!s->live[i].mapped)
            continue;
        held[n++] = s->index.slot[i].base;
        s->live[i].pins++;
    }
    return n;
}
