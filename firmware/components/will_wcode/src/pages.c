#include "willos/wcode/pages.h"
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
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
    for (unsigned i = 0; i < N; i++) {
        record_t *r = s->index.slot + i;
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
static bool commit(will_code_space_t *s, index_t *next) {
    if (next->seq == UINT32_MAX)
        return false;
    next->magic = MAGIC;
    unsigned at = (++next->seq % 16) * SECTOR;
    next->crc = checksum(next);
    will_code_backend_t *b = &s->io;
    if (!b->erase(b->ctx, at, SECTOR) ||
        !b->write(b->ctx, at, next, offsetof(index_t, crc)) ||
        !b->write(b->ctx, at + offsetof(index_t, crc), &next->crc, 4))
        return false;
    s->index = *next;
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
static will_status_t install(will_code_space_t *s, const will_code_page_t *p,
                             will_code_pull_t pull, void *ctx, unsigned batch,
                             int *out) {
    int target = -1, victim = -1, used = 0;
    index_t next = s->index;
    for (int i = 0; i < N; i++) {
        if (!next.slot[i].id) {
            if (target < 0 || next.slot[i].wear < next.slot[target].wear)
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
    if (target < 0 || (used >= N - 1 && victim < 0))
        return WILL_ERR_NO_SPACE;
    if (!pull)
        return WILL_ERR_OFFLINE;
    unsigned base = (target + 1) * PAGE;
    unsigned received = 0, written = 0, pending = 0;
    bool erased = false;
    while (written < PAGE) {
        if (received < p->unit.byte_size) {
            unsigned n = p->unit.byte_size - received;
            if (n > batch) n = batch;
            if (n > sizeof s->buffer - pending) n = sizeof s->buffer - pending;
            uint64_t started = now_us();
            will_status_t rc = pull(ctx, p, received, s->buffer + pending, n);
            s->stats.pull_us += now_us() - started;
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
        unsigned next = remaining < batch ? remaining : batch;
        if (remaining && next <= sizeof s->buffer - pending)
            continue;
        if (!remaining && pending < sizeof s->buffer &&
            written + pending < PAGE)
            continue;
        if (!erased) {
            uint64_t started = now_us();
            bool ok = s->io.erase(s->io.ctx, base, PAGE);
            s->stats.erase_us += now_us() - started;
            if (!ok) return WILL_ERR_IO;
            s->stats.erases++;
            erased = true;
        }
        unsigned n = pending & ~3u;
        if (n) {
            uint64_t started = now_us();
            bool ok = s->io.write(s->io.ctx, base + written, s->buffer, n);
            s->stats.write_us += now_us() - started;
            if (!ok) return WILL_ERR_IO;
            s->stats.writes++;
            written += n;
            pending -= n;
            memmove(s->buffer, s->buffer + n, pending);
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
    *out = target;
    return WILL_OK;
}
will_status_t will_wcode_acquire_page(will_code_space_t *s, uintptr_t pc,
                                      will_code_pull_t pull, void *ctx,
                                      unsigned batch) {
    if (!s || !batch || batch > sizeof s->buffer)
        return WILL_ERR_INVALID;
    const will_code_page_t *p = will_wcode_lookup(s->manifest, pc);
    if (!p)
        return WILL_ERR_NOT_FOUND;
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
            s->index.slot[i].id = 0;
            s->live[i] = (live_t){0};
            i = N;
        } else
            s->live[i].verified = true;
    }
    bool repeat = i < N;
    if (!repeat) {
        will_status_t rc = install(s, p, pull, ctx, batch, &i);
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
