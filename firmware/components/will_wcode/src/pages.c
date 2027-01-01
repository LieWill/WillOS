#include "willos/wcode/pages.h"
#include "footer_internal.h"
#include "willos/common/endian.h"
#include <stdlib.h>
#include <string.h>
#if WILL_WCODE_DMA_ENABLED
#include "dma_bounce.h"
#endif
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "willos/idf_crypto.h"
#else
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <time.h>
#endif
enum {
    PAGE = WILL_CODE_SIZE,
    N = WILL_CODE_SLOTS,
    CAP = WILL_CODE_SIZE==16384 ? WILL_CODE_FOOTER_SLOTS : WILL_CODE_SLOTS,
    SECTOR = 4096,
    INDEX_STRIDE = WILL_CODE_SIZE == 16384 ? 8192 : 4096,
    INDEX_RING = WILL_CODE_INDEX_BYTES / INDEX_STRIDE,
    MAGIC = WILL_CODE_SIZE == 16384 ? 0x34435057 : 0x32435057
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
_Static_assert(sizeof(index_t) < INDEX_STRIDE, "index overflow");
_Static_assert(N <= 64 && WILL_CODE_STORAGE_BYTES == 1048576, "slot bitmap and cache format");
typedef struct {
    bool verified, mapped, referenced, hot;
    unsigned pins;
    uint64_t age;
} live_t;
typedef struct { const void *source; bool mapped; unsigned pins; } local_t;
typedef enum {
    SLOT_FREE, SLOT_PREERASING, SLOT_ERASED, SLOT_WRITING, SLOT_VERIFYING, SLOT_COMMITTED
} slot_phase_t;
struct will_code_space {
    const will_code_manifest_t *manifest;
    will_code_backend_t io;
    index_t index;
    live_t live[CAP];
    record_t footer_extra[CAP>N?CAP-N:1];
    local_t *local; /* allocated only for opt-in immutable images */
    uint32_t history[N - 1];
    unsigned ghost, hand, mapped;
    uint32_t preferred;
    uint64_t clock;
    will_code_stats_t stats;
    will_code_write_options_t options;
    uint8_t *bounce;
    uint64_t durable_used; /* Before manifest filtering or digest rejection. */
    /* Pending sector costs, including abandoned installs. Persist rounded
     * page equivalents with the next ordinary index transaction. */
    uint32_t sectors[CAP];
    bool heap_sampled;
    bool footer,footer_lru;
    const will_code_footer_manifest_t *footer_manifest;
    unsigned footer_slots,index_slots;
    uint64_t footer_retired,footer_duplicates,footer_uncertain_conflicts;
    uint8_t footer_reclaim_page[CAP],footer_duplicate_of[CAP];
    uint64_t footer_conflicts; /* indexed by selected canonical slot */
    uint64_t footer_quarantine; /* non-erased, not authoritative */
    uint64_t footer_pending; /* FF tail, whole slot never proven blank */
    slot_phase_t phase[CAP];
    bool durable_known, preerase_active, preerase_attempted;
    uint8_t preerase_slot, preerase_progress;
    uint32_t preerase_seq;
#if WILL_WCODE_DMA_ENABLED
    will_wcode_dma_t *dma;
    unsigned dma_pending_bytes;
    _Alignas(WILL_WCODE_DMA_ALIGN) uint8_t buffer[8192];
#else
    uint8_t buffer[8192];
#endif
};
#if WILL_WCODE_DMA_ENABLED
static bool end_bounce(will_code_space_t *s);
#endif
static unsigned slot_count(const will_code_space_t *s) {
    return s->footer?s->footer_slots:s->index_slots;
}
static record_t *record_at(will_code_space_t *s,unsigned i) {
    if(i>=CAP)abort();
    return i<N?s->index.slot+i:s->footer_extra+(i-N);
}
static const record_t *record_const(const will_code_space_t *s,unsigned i) {
    if(i>=CAP)abort();
    return i<N?s->index.slot+i:s->footer_extra+(i-N);
}
static unsigned slot_offset(const will_code_space_t *s,unsigned i) {
    return (s->footer?0u:WILL_CODE_INDEX_BYTES) + i*PAGE;
}
static uint8_t *footer_scratch(void) {
#ifdef ESP_PLATFORM
    return heap_caps_malloc(WILL_FOOTER_PAGE,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
#else
    return malloc(WILL_FOOTER_PAGE);
#endif
}
static bool all_ff(const uint8_t *b,unsigned n) {
    for(unsigned i=0;i<n;i++)if(b[i]!=UINT8_MAX)return false;
    return true;
}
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
bool will_wcode_uses_manifest(const will_code_space_t *s, const will_code_manifest_t *m) {
    return s && m && s->manifest == m && s->io.mappings && s->io.map_rx && s->io.unmap;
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
will_code_space_t *will_wcode_open_index_region(const will_code_manifest_t *m,
                                   will_code_backend_t io,unsigned slots) {
    if (slots<2 || slots>N || will_wcode_manifest_validate(m) != WILL_OK || !io.read || !io.write ||
        !io.erase || (io.mappings && (!io.map_rx || !io.unmap)))
        return NULL;
#if WILL_WCODE_DMA_ENABLED
    will_code_space_t *s = will_wcode_dma_space_alloc(sizeof(*s));
#else
    will_code_space_t *s = calloc(1, sizeof(*s));
#endif
    if (!s)
        return NULL;
    s->manifest = m;
    s->io = io;s->index_slots=slots;
    index_t idx;
    for (unsigned i = 0; i < INDEX_RING; i++) {
        if (!io.read(io.ctx, i * INDEX_STRIDE, &idx, sizeof idx)) {
            free(s);
            return NULL;
        }
        if (idx.magic == MAGIC && idx.seq % INDEX_RING == i && idx.seq > s->index.seq &&
            idx.crc == checksum(&idx))
            s->index = idx;
    }
    /* An index from a conflicting larger region must never authorize a
     * physical slot beyond this backend's explicitly reserved extent. */
    for(unsigned i=slots;i<N;i++)
        if(s->index.slot[i].id){free(s);return NULL;}
    if(slots<N){
        unsigned used=0;for(unsigned i=0;i<slots;i++)used+=s->index.slot[i].id!=0;
        if(used>=slots){free(s);return NULL;} /* preserve one shadow spare */
    }
    s->durable_known = true;
    for (unsigned i = 0; i < N; i++) {
        record_t *r = s->index.slot + i;
        if (r->id) {
            s->durable_used |= UINT64_C(1) << i;
            s->phase[i] = SLOT_COMMITTED;
        }
        if (!matches(r, will_wcode_lookup(m, r->base)))
            r->id = 0;
        else {
            s->live[i].age = ++s->clock;
            s->stats.recovered++;
        }
    }
    return s;
}
will_code_space_t *will_wcode_open(const will_code_manifest_t *m,
                                  will_code_backend_t io) {
    return will_wcode_open_index_region(m,io,N);
}
static bool hash_once(const void *data,size_t n,uint8_t out[32]) {
#ifdef ESP_PLATFORM
    return will_sha256(data,n,out);
#else
    return SHA256(data,n,out)!=NULL;
#endif
}
bool will_wcode_manifest_footer_digest(const will_code_manifest_t *m,uint8_t out[32]) {
    static const uint8_t domain[]="WILLOS-FOOTER-MANIFEST-3";
    if(!out||(unsigned)PAGE!=WILL_FOOTER_PAGE||will_wcode_manifest_validate(m)!=WILL_OK)return false;
    for(unsigned i=0;i<m->count;i++){
        const will_code_unit_t *u=&m->pages[i].unit;
        static const uint8_t zeros[16]={0};
        if(u->byte_size>WILL_FOOTER_LIMIT||!memcmp(u->build_id,zeros,16)||
           memcmp(u->build_id,m->pages[0].unit.build_id,16))return false;
    }
    size_t bytes=sizeof domain+8+(size_t)m->count*104+(size_t)m->functions*16;
    uint8_t *buf=malloc(bytes);if(!buf)return false;
    uint8_t *p=buf;memcpy(p,domain,sizeof domain);p+=sizeof domain;
#define U32(v) do{will_write_le(p,(v),4);p+=4;}while(0)
    U32(m->count);U32(m->functions);
    for(unsigned i=0;i<m->count;i++){
        const will_code_page_t *v=&m->pages[i];const will_code_unit_t *u=&v->unit;
        U32(u->id);U32(u->provider);U32(u->abi);U32(u->version);U32(u->logical_address);U32(u->byte_size);
        memcpy(p,u->build_id,16);p+=16;
        memcpy(p,u->sha256,32);p+=32;
        memcpy(p,v->layout,32);p+=32;
    }
    for(unsigned i=0;i<m->functions;i++){
        const will_code_entry_t *e=&m->entries[i];
        U32(e->id);U32(e->page_id);U32(e->offset);U32(e->version);
    }
#undef U32
    bool ok=(size_t)(p-buf)==bytes&&hash_once(buf,bytes,out);
    free(buf);return ok;
}
bool will_wcode_footer_manifest_valid(const will_code_footer_manifest_t *f) {
    uint8_t hash[32]={0};
    return f&&f->format==WILL_CODE_MANIFEST_FOOTER_V3&&
           will_wcode_manifest_footer_digest(f->manifest,hash)&&!memcmp(hash,f->sha256,32);
}
static bool footer_bound_page(const will_code_footer_manifest_t *f,
    const will_code_page_t *p,will_code_page_t *bound) {
    *bound=*p;if(!f)return true;
    static const uint8_t domain[]="WILLOS-FOOTER-LAYOUT-3";
    uint8_t bytes[sizeof domain+64];
    memcpy(bytes,domain,sizeof domain);
    memcpy(bytes+sizeof domain,f->sha256,32);
    memcpy(bytes+sizeof domain+32,p->layout,32);
    return hash_once(bytes,sizeof bytes,bound->layout);
}
static void footer_record(will_code_space_t *s,unsigned i,const will_code_page_t *p) {
    record_t *r=record_at(s,i);r->id=p->unit.id;r->base=(uint32_t)p->unit.logical_address;
    r->abi=p->unit.abi;r->length=p->unit.byte_size;
    memcpy(r->hash,p->unit.sha256,sizeof r->hash);memcpy(r->layout,p->layout,sizeof r->layout);
    s->phase[i]=SLOT_COMMITTED;s->durable_used|=UINT64_C(1)<<i;
    s->live[i]=(live_t){.verified=true,.age=++s->clock};
}
static will_code_space_t *open_footer(const will_code_manifest_t *m,const will_code_footer_manifest_t *f,
                                    will_code_backend_t io,unsigned slots,will_status_t *error,bool lazy) {
    if(error)*error=WILL_ERR_INVALID;
    if ((unsigned)PAGE!=WILL_FOOTER_PAGE || !slots || slots>(f?CAP:N) ||
        !io.read || !io.write || !io.erase ||
        (io.mappings&&(!io.map_rx||!io.unmap))) return NULL;
    /* The production wrapper verifier already validates the base manifest
     * and every payload limit. Keep the independent check for legacy packs. */
    if(f) {
        if(slots<2||f->manifest!=m||!will_wcode_footer_manifest_valid(f))return NULL;
    } else {
        if(will_wcode_manifest_validate(m)!=WILL_OK)return NULL;
        for(unsigned n=0;n<m->count;n++)
            if(m->pages[n].unit.byte_size>WILL_FOOTER_LIMIT)return NULL;
    }
    if(f){
        /* Conservative format fence: a possible old index (even a torn one
         * retaining magic) is never interpreted as a Footer region. */
        for(unsigned at=0;at<slots*PAGE&&at<WILL_CODE_INDEX_BYTES;at+=8192){
            uint8_t bytes[4];
            if(!io.read(io.ctx,at,bytes,4)){if(error)*error=WILL_ERR_IO;return NULL;}
            uint32_t magic=(uint32_t)will_read_le(bytes,4);
            if(magic==UINT32_C(0x34435057)||magic==UINT32_C(0x32435057)){
                if(error)*error=WILL_ERR_STALE;
                return NULL;
            }
        }
    }
#if WILL_WCODE_DMA_ENABLED
    will_code_space_t *s=will_wcode_dma_space_alloc(sizeof *s);
#else
    will_code_space_t *s=calloc(1,sizeof *s);
#endif
    uint8_t *scratch=footer_scratch();
    if(!s||!scratch){free(s);free(scratch);if(error)*error=WILL_ERR_NO_SPACE;return NULL;}
    s->manifest=m;s->io=io;s->footer=true;s->footer_slots=slots;s->footer_lru=f!=NULL;
    s->footer_manifest=f;s->durable_known=true;
    uint64_t started=now_us();
    for(unsigned i=0;i<slots;i++) {
        if(lazy) {
            uint8_t tail[WILL_FOOTER_SIZE];
            if(!io.read(io.ctx,slot_offset(s,i)+WILL_FOOTER_OFFSET,tail,sizeof tail)){
                free(scratch);free(s);if(error)*error=WILL_ERR_IO;return NULL;
            }
            if(all_ff(tail,sizeof tail)){
                s->footer_pending|=UINT64_C(1)<<i;
                s->stats.footer_scanned_slots++;
                continue;
            }
        }
        if(!io.read(io.ctx,slot_offset(s,i),scratch,PAGE)){
            free(scratch);free(s);if(error)*error=WILL_ERR_IO;return NULL;
        }
        s->stats.footer_scanned_slots++;
        if(all_ff(scratch,PAGE))continue;
        uintptr_t address=(uintptr_t)will_read_le(scratch+WILL_FOOTER_OFFSET+80,4);
        const will_code_page_t *p=will_wcode_lookup(m,address);will_code_page_t bound;
        if(p&&footer_bound_page(f,p,&bound)){
            if(will_wcode_footer_validate_image(&bound,scratch)==WILL_OK){
                unsigned j=0;while(j<i&&!matches(record_const(s,j),p))j++;
                if(j==i){footer_record(s,i,p);s->stats.recovered++;continue;}
                /* Lowest physical complete identity remains canonical. */
                s->footer_conflicts|=UINT64_C(1)<<j;
                if(f){s->footer_duplicates|=UINT64_C(1)<<i;s->footer_duplicate_of[i]=(uint8_t)j;
                    s->footer_reclaim_page[i]=(uint8_t)(p-m->pages);}
            }else if(f&&will_wcode_footer_validate_retired_image(&bound,scratch)==WILL_OK){
                s->footer_retired|=UINT64_C(1)<<i;
                s->footer_reclaim_page[i]=(uint8_t)(p-m->pages);
            }
        }
        s->footer_quarantine|=UINT64_C(1)<<i;
    }
    s->stats.footer_scan_us=now_us()-started;
    free(scratch);if(error)*error=WILL_OK;return s;
}
will_code_space_t *will_wcode_open_footer(const will_code_manifest_t *m,will_code_backend_t io,unsigned slots) {
    return open_footer(m,NULL,io,slots,NULL,false);
}
will_code_space_t *will_wcode_open_footer_lru(const will_code_footer_manifest_t *f,
    will_code_backend_t io,unsigned slots,will_status_t *error) {
    if(!f){if(error)*error=WILL_ERR_INVALID;return NULL;}
    return open_footer(f->manifest,f,io,slots,error,false);
}
will_code_space_t *will_wcode_open_footer_lru_lazy(const will_code_footer_manifest_t *f,
    will_code_backend_t io,unsigned slots,will_status_t *error) {
    if(!f){if(error)*error=WILL_ERR_INVALID;return NULL;}
    return open_footer(f->manifest,f,io,slots,error,true);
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

typedef enum { VALID, HASH_MISMATCH, READ_ERROR, HASH_ERROR } verification_t;
static verification_t digest_result(page_digest_t *h, const uint8_t *expected, bool ok) {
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
    if (!ok) return HASH_ERROR;
    return memcmp(hash, expected, sizeof hash) ? HASH_MISMATCH : VALID;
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
    return digest_result(&hash, p->unit.sha256, ok) == VALID;
}

static verification_t verify(will_code_space_t *s, unsigned slot,
                             const uint8_t *expected) {
    page_digest_t hash;
    bool ok = digest_begin(&hash), read_error = false;
    for (unsigned k = 0; ok && k < PAGE; k += sizeof s->buffer) {
        if (!s->io.read(s->io.ctx, WILL_CODE_INDEX_BYTES + slot * PAGE + k, s->buffer,
                        sizeof s->buffer)) {
            read_error = true;
            ok = false;
        } else ok = digest_update(&hash, s->buffer, sizeof s->buffer);
    }
    verification_t result = digest_result(&hash, expected, ok);
    if (read_error) result = READ_ERROR;
    if (result == READ_ERROR) ++s->stats.read_errors;
    if (result == HASH_ERROR) ++s->stats.hash_errors;
    if (result == HASH_MISMATCH) ++s->stats.corrupt;
    return result;
}
static bool detach_local(will_code_space_t *s, unsigned i) {
    local_t *l=s->local+i;
    if(l->pins) return false;
    if(l->mapped) {
        if(!s->io.unmap(s->io.ctx,s->manifest->pages[i].unit.logical_address)) return false;
        l->mapped=false;
        --s->mapped;
        ++s->stats.unmaps;
    }
    return true;
}

static bool page_identity(const will_code_page_t *a,const will_code_page_t *b) {
    return a->unit.id==b->unit.id && a->unit.provider==b->unit.provider &&
        a->unit.abi==b->unit.abi && a->unit.version==b->unit.version &&
        a->unit.logical_address==b->unit.logical_address &&
        a->unit.byte_size==b->unit.byte_size &&
        !memcmp(a->unit.build_id,b->unit.build_id,sizeof a->unit.build_id) &&
        !memcmp(a->unit.sha256,b->unit.sha256,sizeof a->unit.sha256) &&
        !memcmp(a->layout,b->layout,sizeof a->layout);
}
will_status_t will_wcode_register_local_image(will_code_space_t *s, will_node_id_t node,
    const will_code_page_t *claimed,const void *source,size_t size) {
    if(s&&s->footer)return WILL_ERR_UNSUPPORTED;
    if(!s||!claimed||!source||size!=PAGE||((uintptr_t)source&(PAGE-1))||
       !s->io.mappings||!s->io.validate_local||!s->io.map_local_rx)
        return WILL_ERR_INVALID;
    const will_code_page_t *p=will_wcode_lookup(s->manifest,claimed->unit.logical_address);
    if(!p||node!=p->unit.provider||!page_identity(p,claimed)) return WILL_ERR_STALE;
    unsigned i=(unsigned)(p-s->manifest->pages);
    if(s->local&&s->local[i].source) return WILL_ERR_BUSY;
    for(unsigned j=0;j<N;j++)
        if(matches(&s->index.slot[j],p)&&(s->live[j].mapped||s->live[j].pins))
            return WILL_ERR_BUSY;
    if(!s->io.validate_local(s->io.ctx,source,size)) return WILL_ERR_UNSUPPORTED;
    /* SHA covers the entire physical page. The digest helper hashes the
       manifest wire bytes plus zero padding; require physical padding zero. */
    const uint8_t *bytes=source;
    for(unsigned k=p->unit.byte_size;k<PAGE;k++) if(bytes[k]) return WILL_ERR_INVALID;
    if(!will_wcode_page_matches_digest(p,bytes,p->unit.byte_size)) return WILL_ERR_INVALID;
    if(!s->local) {
        s->local=calloc(s->manifest->count,sizeof *s->local);
        if(!s->local) return WILL_ERR_NO_SPACE;
    }
    s->local[i].source=source;
    return WILL_OK;
}
static bool local_room(will_code_space_t *s) {
    if(s->mapped<s->io.mappings) return true;
    if(s->local) for(unsigned i=0;i<s->manifest->count;i++)
        if(s->local[i].mapped&&!s->local[i].pins&&detach_local(s,i)) return true;
    return false;
}
static bool detach(will_code_space_t *s, unsigned i) {
    live_t *l = s->live + i;
    if (l->pins)
        return false;
    if (!l->mapped)
        return true;
    if (!s->io.unmap(s->io.ctx, record_at(s,i)->base))
        return false;
    l->mapped = false;
    s->mapped--;
    s->stats.unmaps++;
    return true;
}
void will_wcode_preerase_discard(will_code_space_t *s) {
    if (!s || !s->preerase_active) return;
    s->phase[s->preerase_slot] = SLOT_FREE;
    s->preerase_active = false;
    s->preerase_progress = 0;
    s->stats.preerase_discarded++;
}
static bool durable_free(const will_code_space_t *s, unsigned i) {
    return s->durable_known && i < s->index_slots && !(s->durable_used & (UINT64_C(1) << i)) &&
           s->phase[i] < SLOT_WRITING &&
           !s->index.slot[i].id && !s->live[i].pins && !s->live[i].mapped;
}
static uint64_t wear_cost(const will_code_space_t *s, unsigned i) {
    return (uint64_t)s->index.slot[i].wear * (PAGE / SECTOR) + s->sectors[i];
}
static void record_erase(will_code_space_t *s, unsigned i, unsigned sectors) {
    if (s->sectors[i] <= UINT32_MAX - sectors) s->sectors[i] += sectors;
    else s->sectors[i] = UINT32_MAX;
    s->stats.erase_sector_count += sectors;
    if (sectors == PAGE / SECTOR) ++s->stats.erase_page_count;
}
static bool preerase_matches(const will_code_space_t *s, unsigned i) {
    return s->preerase_active && s->preerase_seq == s->index.seq &&
           s->preerase_slot == i && durable_free(s, i);
}
will_status_t will_wcode_configure_io(will_code_space_t *s,
                                     const will_code_write_options_t *options) {
#if WILL_WCODE_DMA_ENABLED
    if (s && s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    if (!s) return WILL_ERR_INVALID;
    will_code_write_options_t next = options ? *options : (will_code_write_options_t){0};
    if(s->footer&&(next.preerase||next.write_quantum||next.bounce_bytes))return WILL_ERR_UNSUPPORTED;
    if ((next.write_quantum & 3u) || next.write_quantum > sizeof s->buffer ||
        (next.bounce_bytes & 3u) || next.bounce_bytes > 1024)
        return WILL_ERR_INVALID;
    if (!next.preerase) will_wcode_preerase_discard(s);
    s->options = next;
    return WILL_OK;
}
will_status_t will_wcode_preerase_step(will_code_space_t *s, bool demand,
                                      bool idle, bool pressure) {
#if WILL_WCODE_DMA_ENABLED
    if (s && s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    if (!s) return WILL_ERR_INVALID;
    if(s->footer)return WILL_ERR_UNSUPPORTED;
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
                wear_cost(s, i) < wear_cost(s, target)))
                target = i;
        if (target < 0) return WILL_ERR_NO_SPACE;
        s->preerase_active = s->preerase_attempted = true;
        s->preerase_seq = s->index.seq;
        s->preerase_slot = target;
        s->phase[target] = SLOT_PREERASING;
        s->preerase_progress = 0;
    }
    if (s->preerase_progress == PAGE / SECTOR) return WILL_ERR_BUSY;
    unsigned offset = WILL_CODE_INDEX_BYTES + s->preerase_slot * PAGE +
                      s->preerase_progress * SECTOR;
    uint64_t start = now_us();
    bool ok = s->io.erase(s->io.ctx, offset, SECTOR);
    s->stats.preerase_us += now_us() - start;
    if (!ok) {
        s->stats.preerase_failed++;
        will_wcode_preerase_discard(s);
        return WILL_ERR_IO;
    }
    record_erase(s, s->preerase_slot, 1);
    s->stats.preerase_units++;
    if (++s->preerase_progress == PAGE / SECTOR) {
        s->phase[s->preerase_slot] = SLOT_ERASED;
        s->stats.preerase_prepared++;
    }
    return WILL_OK;
}
static bool commit(will_code_space_t *s, index_t *next) {
    will_wcode_preerase_discard(s);
    if (!s->durable_known || next->seq == UINT32_MAX)
        return false;
    next->magic = MAGIC;
    unsigned at = (++next->seq % INDEX_RING) * INDEX_STRIDE;
    for (unsigned i = 0; i < N; ++i) {
        uint64_t pages = (wear_cost(s, i) + PAGE / SECTOR - 1) / (PAGE / SECTOR);
        next->slot[i].wear = pages > UINT32_MAX ? UINT32_MAX : (uint32_t)pages;
    }
    next->crc = checksum(next);
    will_code_backend_t *b = &s->io;
    if (!b->erase(b->ctx, at, INDEX_STRIDE) ||
        !b->write(b->ctx, at, next, offsetof(index_t, crc)) ||
        !b->write(b->ctx, at + offsetof(index_t, crc), &next->crc, 4)) {
        /* A failing backend may have persisted a partial or full CRC.
         * Fence mutation until reopen chooses the actual durable index. */
        s->durable_known = false;
        return false;
    }
    s->index = *next;
    memset(s->sectors, 0, sizeof s->sectors);
    s->durable_used = 0;
    for (unsigned i = 0; i < N; ++i) {
        s->phase[i] = next->slot[i].id ? SLOT_COMMITTED : SLOT_FREE;
        if (next->slot[i].id) s->durable_used |= UINT64_C(1) << i;
    }
    s->preerase_attempted = false;
    return true;
}
#ifdef WILL_CODE_HOT_COMPARE
/* Test fixture ONLY: actual pre-optimization algorithm, no artificial delay. */
static bool compare_old;
void will_code_hot_compare_set(bool legacy) { compare_old=legacy; }
static void touch_compare_old(will_code_space_t *s, unsigned i, bool repeat) {
    live_t *l = s->live + i;
    if (!repeat)
        for (unsigned j = 0; j < N - 1; j++)
            if (s->history[j] == record_at(s,i)->id)
                repeat = true;
    l->hot |= repeat;
    l->referenced = true;
    l->age = ++s->clock;
    int oldest = -1, count = 0;
    for (unsigned j = 0; j < slot_count(s); j++)
        if (s->live[j].hot) {
            count++;
            if (oldest < 0 || s->live[j].age < s->live[oldest].age)
                oldest = j;
        }
    if (count > 10)
        s->live[oldest].hot = false;
}
#endif
static void touch(will_code_space_t *s, unsigned i, bool repeat) {
#ifdef WILL_CODE_HOT_COMPARE
    if(compare_old) {touch_compare_old(s,i,repeat);return;}
#endif
    live_t *l = s->live + i;
    l->referenced = true;
    l->age = ++s->clock;
    /* A resident hit never increases the hot set. The only 0->1 transition
     * is below; every other path clears or preserves hot. Thus its cap needs
     * rescanning only on promotion, not on every mapped acquire. */
    if (l->hot)
        return;
    if (!repeat) {
        const uint32_t id = record_const(s,i)->id;
        for (unsigned j = 0; j < N - 1; j++)
            if (s->history[j] == id) {
                repeat = true;
                break;
            }
    }
    if (!repeat)
        return;
    l->hot = true;
    int oldest = -1, count = 0;
    const unsigned slots=slot_count(s);
    for (unsigned j = 0; j < slots; j++)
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
    unsigned page = (record_const(s,i)->base - WILL_CODE_BASE) / PAGE;
    return 2 * ((s->preferred >> page) & 1u) + s->live[i].hot;
}
/* Flash mutation happens only on the loader task. Each accepted begin
 * is drained before its buffer can be reused or released. */
static bool erase_data(will_code_space_t *s, unsigned base) {
    unsigned slot = (base - WILL_CODE_INDEX_BYTES) / PAGE;
    if (preerase_matches(s, slot) && s->phase[slot] == SLOT_ERASED) {
        s->phase[slot] = SLOT_WRITING;
        s->preerase_active = false;
        s->preerase_progress = 0;
        s->stats.preerase_used++;
        return true;
    }
    will_wcode_preerase_discard(s);
    uint64_t started = now_us();
    bool ok = s->io.erase(s->io.ctx, base, PAGE);
    s->stats.erase_us += now_us() - started;
    if (ok) {
        s->phase[slot] = SLOT_WRITING;
        record_erase(s, slot, PAGE / SECTOR);
        s->stats.erases++;
    }
    return ok;
}
#ifdef ESP_PLATFORM
static void sample_heap(will_code_space_t *s) {
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    size_t avail = heap_caps_get_free_size(caps);
    size_t largest = heap_caps_get_largest_free_block(caps);
    if (!s->heap_sampled || avail < s->stats.min_internal_free)
        s->stats.min_internal_free = avail;
    if (!s->heap_sampled || largest < s->stats.min_largest_internal)
        s->stats.min_largest_internal = largest;
    s->heap_sampled = true;
}
#endif
static void begin_bounce(will_code_space_t *s) {
    if (!s->options.bounce_bytes) return;
#ifdef ESP_PLATFORM
    sample_heap(s);
    if (esp_ptr_in_dram(s->buffer)) return;
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    unsigned n = s->options.bounce_bytes;
#endif
#if WILL_WCODE_DMA_ENABLED
    if (will_wcode_dma_source(s->buffer, sizeof s->buffer)) {
        /* Two contiguous internal banks, one DMA-owned and one CPU-owned.
         * Preserve the small CPU-only allocation if headroom is limited. */
        size_t size = 2u * WILL_WCODE_DMA_BANK;
#ifdef ESP_PLATFORM
        /* Extra 4 KiB headroom for the driver, backlog and per-copy
         * TX/RX descriptors beyond the existing CPU-bounce reserves. */
        if (heap_caps_get_free_size(caps) >= size + 8192 + 4096 &&
            heap_caps_get_largest_free_block(caps) >= size + 4096 + 1024)
#endif
            s->bounce = will_wcode_dma_bounce_alloc(size);
        if (s->bounce) {
            s->dma = will_wcode_dma_open();
            if (s->dma) ++s->stats.dma_eligible;
        }
        if (!s->dma) ++s->stats.dma_setup_failures;
    }
#endif
#ifdef ESP_PLATFORM
    /* Preserve critical internal reserves, including the largest block. */
    if (!s->bounce && heap_caps_get_free_size(caps) >= n + 8192 &&
        heap_caps_get_largest_free_block(caps) >= n + 4096)
        s->bounce = heap_caps_malloc(n, caps);
    if (s->bounce && (!esp_ptr_in_dram(s->bounce) || ((uintptr_t)s->bounce & 3u))) {
        free(s->bounce);
        s->bounce = NULL;
    }
    sample_heap(s);
#else
    if (!s->bounce) s->bounce = malloc(s->options.bounce_bytes);
#endif
    if (!s->bounce) s->stats.bounce_fallbacks++;
}
#if WILL_WCODE_DMA_ENABLED
static bool end_bounce(will_code_space_t *s) {
    if (s->dma) {
        if (s->dma_pending_bytes) {
            if (!will_wcode_dma_poll(s->dma)) return false;
            ++s->stats.dma_completed;
            s->stats.dma_bytes += s->dma_pending_bytes;
            s->dma_pending_bytes = 0;
        }
        if (!will_wcode_dma_close(s->dma)) return false;
        s->dma = NULL;
    }
    free(s->bounce);
    s->bounce = NULL;
    return true;
}
will_status_t will_wcode_dma_quiesce(will_code_space_t *s) {
    if (!s) return WILL_ERR_INVALID;
    return !s->dma || end_bounce(s) ? WILL_OK : WILL_ERR_BUSY;
}
/* Only s->buffer is a DMA source; stream_async drains its independent
 * network 'next' buffer before freeing it, including DMA timeout. A
 * timed-out accepted transfer retains s and the original bounce and is
 * never followed by a Flash write, CPU copy, or source-buffer reuse. */
static will_status_t stage_dma(will_code_space_t *s, const uint8_t *buf, unsigned n) {
    /* Queue at most one descriptor-sized aligned prefix. CPU stages the
     * remainder (including the second bank) while the flash gate is held.
     * Never touch DMA-owned cache lines or issue flash I/O until drained. */
    unsigned prefix = n < WILL_WCODE_DMA_BANK ? n : WILL_WCODE_DMA_BANK;
    prefix &= ~(WILL_WCODE_DMA_ALIGN - 1u);
    if (prefix == WILL_WCODE_DMA_BANK) prefix -= WILL_WCODE_DMA_ALIGN;
    if (buf == s->buffer && prefix >= WILL_WCODE_DMA_MIN &&
        will_wcode_dma_source(buf, prefix)) {
        uint64_t started = now_us();
        if (will_wcode_dma_submit(s->dma, s->bounce, buf, prefix)) {
            ++s->stats.dma_submitted;
            memcpy(s->bounce + prefix, buf + prefix, n - prefix);
            bool complete = will_wcode_dma_wait(s->dma);
            s->stats.dma_wait_us += now_us() - started;
            if (!complete) {
                ++s->stats.dma_timeouts;
                s->dma_pending_bytes = prefix;
                return WILL_ERR_TIMEOUT;
            }
            ++s->stats.dma_completed;
            s->stats.dma_bytes += prefix;
            s->stats.dma_fallback_bytes += n - prefix;
            return WILL_OK;
        }
        ++s->stats.dma_submit_failures;
    }
    memcpy(s->bounce, buf, n);
    s->stats.dma_fallback_bytes += n;
    return WILL_OK;
}
#endif
static will_status_t write_data(will_code_space_t *s, unsigned position,
                               const uint8_t *buf, unsigned length) {
#if WILL_WCODE_DMA_ENABLED
    if (s->dma) {
        if (length > 2u * WILL_WCODE_DMA_BANK) return WILL_ERR_INVALID;
        will_status_t rc = stage_dma(s, buf, length);
        if (rc) return rc;
        buf = s->bounce;
        s->stats.bounce_bytes += length;
    }
#endif
    while (length) {
        unsigned n = length;
        if (s->options.write_quantum && (!s->options.bounce_bytes || s->bounce)) {
            unsigned room = s->options.write_quantum -
                            position % s->options.write_quantum;
            if (n > room) n = room;
        }
        const uint8_t *source = buf;
#if WILL_WCODE_DMA_ENABLED
        if (!s->dma)
#endif
        if (s->bounce) {
            if (n > s->options.bounce_bytes) n = s->options.bounce_bytes;
            memcpy(s->bounce, buf, n);
            source = s->bounce;
#if WILL_WCODE_DMA_ENABLED
            s->stats.dma_fallback_bytes += n;
#endif
            s->stats.bounce_bytes += n;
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
        if (!ok) return WILL_ERR_IO;
        s->stats.writes++;
        position += n;
        buf += n;
        length -= n;
    }
    return WILL_OK;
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
    return plan->requests >= 2 && !(plan->batch & 3u) &&
           plan->tail && plan->tail <= 8192 &&
           (uint64_t)plan->batch * (plan->requests - 1u) + plan->tail == bytes;
}
static unsigned fragment_cost(unsigned n, unsigned single, unsigned stride,
                              unsigned header) {
    uint64_t wire = (uint64_t)n + header;
    if (wire <= single) return 1;
    uint64_t count = (wire + stride - 1u) / stride;
    return count > 64 ? 65 : (unsigned)count;
}
will_code_pull_plan_t will_wcode_plan_page(unsigned bytes, unsigned max_batch,
    unsigned single_payload, unsigned stride, unsigned rpc_hdr, bool enable) {
    unsigned cap = max_batch > 8192 ? 8192 : max_batch;
    will_code_pull_plan_t best = {.batch = cap};
    if (!enable || !cap || !bytes || bytes > PAGE || !single_payload || !stride)
        return best;
    uint64_t wire = (uint64_t)stride * 64;
    if (wire < single_payload) wire = single_payload;
    if (wire <= rpc_hdr) return (will_code_pull_plan_t){0};
    if (wire - rpc_hdr < cap) cap = (unsigned)(wire - rpc_hdr);
    best.batch = cap;
    if (bytes <= cap || cap < 4) return best;
    /* Bound the search to the minimal RPC count. Each non-final pull
     * must be independently writable in a pipeline. If alignment would
     * add a round trip, keep the serial coalescing path. */
    unsigned repeat = (bytes - 1) / cap;
    unsigned first = ((bytes - cap + repeat - 1) / repeat + 3u) & ~3u;
    unsigned last = (bytes - 1) / repeat;
    unsigned cost = UINT32_MAX;
    for (unsigned n = first; n <= cap && n <= last; n += 4) {
        unsigned tail = bytes - n * repeat;
        unsigned total = repeat * fragment_cost(n, single_payload, stride, rpc_hdr)
                         + fragment_cost(tail, single_payload, stride, rpc_hdr);
        if (total <= cost) {
            cost = total;
            best = (will_code_pull_plan_t){.batch=n, .tail=tail, .requests=repeat+1};
        }
    }
    return best;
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
        will_status_t written_rc = write_data(s, base + written, current, length);
        /* Drain even on I/O or DMA timeout: the network task still owns
         * next, distinct from s->buffer retained by the pending DMA. */
        if (upcoming) rc = finish_pull(s, a, ctx, upcoming, &t);
        if (written_rc) return written_rc;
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
        rc = write_data(s, base + written, current, n);
        if (rc) return rc;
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
static bool footer_io_read(void *ctx,unsigned a,void *dst,size_t n) {
    will_code_space_t *s=ctx;uint64_t t=now_us();
    bool ok=s->io.read(s->io.ctx,a,dst,n);s->stats.footer_read_us+=now_us()-t;
    if(!ok)s->stats.read_errors++;
    return ok;
}
static bool footer_io_write(void *ctx,unsigned a,const void *src,size_t n) {
    will_code_space_t *s=ctx;uint64_t t=now_us();s->stats.program_calls++;
    s->stats.program_bytes+=n;
    bool ok=s->io.write(s->io.ctx,a,src,n);uint64_t dt=now_us()-t;
    s->stats.write_us+=dt;s->stats.program_us+=dt;if(ok)s->stats.writes++;
    return ok;
}
static will_status_t footer_evict(will_code_space_t *,unsigned);
static unsigned footer_free_count(const will_code_space_t *s) {
    unsigned n=0;uint64_t used=s->durable_used|s->footer_quarantine|s->footer_pending;
    for(unsigned i=0;i<s->footer_slots;i++)if(!(used&(UINT64_C(1)<<i)))n++;
    return n;
}
/* Only allocation needs to classify candidates. A torn prefix with an
 * erased tail is not a blank slot. Full reads are bounded by 64 candidates
 * and never mutate media; both verified spare slots precede any write. */
static will_status_t footer_check_blanks(will_code_space_t *s,unsigned needed) {
    if(!s->footer_pending||footer_free_count(s)>=needed)return WILL_OK;
    uint8_t *scratch=footer_scratch();
    if(!scratch)return WILL_ERR_NO_SPACE;
    unsigned count=footer_free_count(s);
    for(unsigned i=0;i<s->footer_slots&&count<needed;i++){
        uint64_t bit=UINT64_C(1)<<i;
        if(!(s->footer_pending&bit))continue;
        if(!footer_io_read(s,slot_offset(s,i),scratch,PAGE)){
            free(scratch);return WILL_ERR_IO;
        }
        s->footer_pending&=~bit;
        if(all_ff(scratch,PAGE))count++;
        else s->footer_quarantine|=bit;
    }
    free(scratch);return WILL_OK;
}
static bool footer_clear_marker(will_code_space_t *s,unsigned i) {
    const uint32_t zero=0;uint32_t check=UINT32_MAX;
    unsigned at=slot_offset(s,i)+WILL_FOOTER_COMMIT_AT;
    return s->io.write(s->io.ctx,at,&zero,4)&&
           s->io.read(s->io.ctx,at,&check,4)&&check==0;
}
static bool footer_erase_verified(will_code_space_t *s,unsigned i,uint8_t *scratch) {
    unsigned at=slot_offset(s,i);
    if(!s->io.erase(s->io.ctx,at,PAGE))return false;
    record_erase(s,i,PAGE/SECTOR);s->stats.erases++;
    return s->io.read(s->io.ctx,at,scratch,PAGE)&&all_ff(scratch,PAGE);
}
static void footer_finish_reclaim(will_code_space_t *s,unsigned i) {
    uint64_t bit=UINT64_C(1)<<i;s->footer_quarantine&=~bit;
    s->footer_retired&=~bit;s->footer_duplicates&=~bit;
    s->stats.footer_reclaims++;
}
/* Lazy reclamation never touches unknown media. Validate again immediately
 * before mutating a known retired/duplicate slot. A duplicate may retire
 * only while the selected canonical copy remains committed and verified. */
static will_status_t footer_reclaim_known(will_code_space_t *s) {
    for(unsigned i=0;i<s->footer_slots;i++){
        uint64_t bit=UINT64_C(1)<<i;
        bool duplicate=(s->footer_duplicates&bit)!=0,retired=(s->footer_retired&bit)!=0;
        if(!duplicate&&!retired)continue;
        unsigned page=s->footer_reclaim_page[i],canonical=s->footer_duplicate_of[i];
        if(page>=s->manifest->count)continue;
        const will_code_page_t *p=&s->manifest->pages[page];
        if(duplicate&&(canonical>=s->footer_slots||canonical==i||
            !(s->durable_used&(UINT64_C(1)<<canonical))||!s->live[canonical].verified||
            !matches(record_const(s,canonical),p)))continue;
        if(s->live[i].pins||s->live[i].mapped||(s->durable_used&bit))return WILL_ERR_IO;
        uint8_t *scratch=footer_scratch();will_code_page_t bound;
        if(!scratch)return WILL_ERR_NO_SPACE;
        bool ok=footer_bound_page(s->footer_manifest,p,&bound)&&
            s->io.read(s->io.ctx,slot_offset(s,i),scratch,PAGE)&&
            (duplicate?will_wcode_footer_validate_image(&bound,scratch):
                       will_wcode_footer_validate_retired_image(&bound,scratch))==WILL_OK;
        /* A failing mutation is uncertain. Do not retry automatically in
         * this session, and do not clear canonical conflict protection. */
        s->footer_duplicates&=~bit;s->footer_retired&=~bit;
        if(ok&&duplicate)ok=footer_clear_marker(s,i);
        if(ok)ok=footer_erase_verified(s,i,scratch);
        free(scratch);if(!ok){if(duplicate)s->footer_uncertain_conflicts|=UINT64_C(1)<<canonical;return WILL_ERR_IO;}
        footer_finish_reclaim(s,i);
        if(duplicate){
            bool conflict=false;
            for(unsigned j=0;j<s->footer_slots;j++)
                if((s->footer_duplicates&(UINT64_C(1)<<j))&&s->footer_duplicate_of[j]==canonical)conflict=true;
            /* A prior uncertain duplicate stays quarantined; failure exits
             * immediately, so no conflict should be cleared through it. */
            if(!conflict&&!(s->footer_uncertain_conflicts&(UINT64_C(1)<<canonical)))s->footer_conflicts&=~(UINT64_C(1)<<canonical);
        }
        return WILL_OK;
    }
    return WILL_ERR_NOT_FOUND;
}
static int footer_lru_victim(const will_code_space_t *s) {
    int victim=-1;
    for(unsigned i=0;i<s->footer_slots;i++){
        uint64_t bit=UINT64_C(1)<<i;
        if(!(s->durable_used&bit)||(s->footer_conflicts&bit)||!s->live[i].verified||
           s->live[i].pins||!record_const(s,i)->id)continue;
        if(victim<0||s->live[i].age<s->live[victim].age)victim=(int)i;
    }
    return victim;
}
static will_status_t install_footer_page(will_code_space_t *s,const will_code_page_t *p,
    const will_wcode_loader_config_t *c,const will_code_pull_plan_t *plan,int *out) {
    if(plan?!c->pull:!c->whole_pull)return WILL_ERR_OFFLINE;
    int victim=-1;
    if(s->footer_lru){
        will_status_t checked=footer_check_blanks(s,2);
        if(checked!=WILL_OK)return checked;
        unsigned free_slots=footer_free_count(s);
        while(free_slots<2&&(s->footer_retired||s->footer_duplicates)){
            will_status_t reclaim=footer_reclaim_known(s);
            if(reclaim==WILL_ERR_NOT_FOUND)break;
            if(reclaim!=WILL_OK)return reclaim;
            free_slots=footer_free_count(s);
        }
        if(!free_slots)return WILL_ERR_BUSY;
        if(free_slots==1){
            victim=footer_lru_victim(s);
            if(victim<0)return WILL_ERR_BUSY;
        }
    }
    unsigned i=0;for(;i<s->footer_slots;i++)
        if(!((s->durable_used|s->footer_quarantine|s->footer_pending)&(UINT64_C(1)<<i)))break;
    if(i==s->footer_slots)return WILL_ERR_BUSY;
    will_code_page_t bound;
    if(!footer_bound_page(s->footer_manifest,p,&bound))return WILL_ERR_IO;
    uint8_t *scratch=footer_scratch();
    if(!scratch)return WILL_ERR_NO_SPACE;
    will_status_t rc=WILL_OK;unsigned received=0;
    if(!plan) {
        uint64_t started=now_us();
        rc=c->whole_pull(c->ctx,p,scratch,p->unit.byte_size);
        uint64_t dt=now_us()-started;s->stats.pull_us+=dt;s->stats.pull_wait_us+=dt;
        if(rc==WILL_OK)s->stats.bytes+=p->unit.byte_size;
    } else while(received<p->unit.byte_size){
        unsigned n=will_wcode_plan_length(plan,p->unit.byte_size,received);
        if(!n||n>p->unit.byte_size-received){rc=WILL_ERR_INVALID;break;}
        uint64_t started=now_us();rc=c->pull(c->ctx,p,received,scratch+received,n);
        uint64_t dt=now_us()-started;s->stats.pull_us+=dt;s->stats.pull_wait_us+=dt;
        if(rc)break;
        s->stats.bytes+=n;received+=n;
    }
    if(!rc) {
        /* Quarantine before entering mutating API. Even a false backend
         * return may have persisted some/all bytes including the marker.
         * Reopen is the only way to promote an uncertain complete slot. */
        s->footer_quarantine|=UINT64_C(1)<<i;
        uint64_t started=now_us();
        will_code_backend_t io={.ctx=s,.read=footer_io_read,.write=footer_io_write};
        uint8_t *blank=s->buffer;unsigned blank_bytes=sizeof s->buffer;
#ifdef ESP_PLATFORM
        /* Generic space allocation may reside in external PSRAM. The
         * worker stack and page staging are internal; never hand a raw
         * external pointer to Flash I/O while cache may be stopped. */
        uint8_t internal_blank[512];
        if(!esp_ptr_internal(blank)||!esp_ptr_internal(blank+blank_bytes-1)){
            blank=internal_blank;blank_bytes=sizeof internal_blank;
        }
#endif
        rc=will_wcode_footer_install_staged(&io,slot_offset(s,i),&bound,scratch,
                                           blank,blank_bytes);
        s->stats.commit_us+=now_us()-started;
        if(!rc){s->footer_quarantine&=~(UINT64_C(1)<<i);footer_record(s,i,p);
            s->stats.downloads++;*out=(int)i;}
        else if(rc==WILL_ERR_REJECTED)s->footer_quarantine&=~(UINT64_C(1)<<i);
    }
    free(scratch);
    /* The new complete persistent slot now exists. Only now may a previous
     * valid unpinned LRU page be retired to restore the shadow spare. */
    if(!rc&&victim>=0){
        rc=footer_evict(s,(unsigned)victim);
        if(rc==WILL_OK)s->stats.footer_lru_evictions++;
    }
    return rc;
}
static will_status_t install_remote_page(will_code_space_t *s, const will_code_page_t *p,
                             will_code_pull_t pull, void *ctx, const will_code_pull_plan_t *plan,
                             const will_code_pull_async_t *async_pull, int *out) {
    unsigned batch = plan->batch;
    if (!s->durable_known) return WILL_ERR_IO;
    int target = -1, victim = -1, used = 0;
    index_t next = s->index;
    for (int i = 0; i < N; i++) {
        if (!next.slot[i].id) {
            if (durable_free(s, i) &&
                (target < 0 || wear_cost(s, i) < wear_cost(s, target)))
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
    if (target < 0 || (used >= (int)s->index_slots - 1 && victim < 0))
        return WILL_ERR_NO_SPACE;
    unsigned base = WILL_CODE_INDEX_BYTES + target * PAGE;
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
                will_status_t rc = write_data(s, base + written, s->buffer, n);
                if (rc) return rc;
                written += n;
                pending -= n;
                memmove(s->buffer, s->buffer + n, pending);
            }
        }
    }
    uint64_t started = now_us();
    s->phase[target] = SLOT_VERIFYING;
    verification_t verified = verify(s, target, p->unit.sha256);
    s->stats.verify_us += now_us() - started;
    if (verified != VALID)
        return verified == HASH_MISMATCH ? WILL_ERR_REJECTED : WILL_ERR_IO;
    record_t *r = next.slot + target;
    r->id = p->unit.id;
    r->base = p->unit.logical_address;
    r->length = p->unit.byte_size;
    r->abi = p->unit.abi;
    memcpy(r->hash, p->unit.sha256, 32);
    memcpy(r->layout, p->layout, 32);
    if (used >= (int)s->index_slots - 1) {
        if (!detach(s, victim))
            return WILL_ERR_IO;
        next.slot[victim].id = 0;
    }
    started = now_us();
    bool committed = commit(s, &next);
    s->stats.commit_us += now_us() - started;
    if (!committed)
        return WILL_ERR_IO;
    if (used >= (int)s->index_slots - 1) {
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
static int lookup_resident(will_code_space_t *s, const will_code_page_t *p) {
#ifdef WILL_CODE_HOT_COMPARE
    if(compare_old) {
        for(unsigned i=0;i<slot_count(s);i++)
            if(matches(record_const(s,i),p))return (int)i;
        return -1;
    }
#endif
    const unsigned slots=slot_count(s);
    for(unsigned i=0;i<slots;i++)
        if(matches(record_const(s,i),p))return (int)i;
    return -1;
}
static will_status_t verify_local_slot(will_code_space_t *s, int i,
                                       const will_code_page_t *p) {
    if (i<0||(unsigned)i>=slot_count(s)) return WILL_ERR_NOT_FOUND;
    if (s->live[i].verified) return WILL_OK; /* isolated backend has no external writers */
    uint64_t started = now_us();
    if(s->footer) {
        /* Never fall through to the legacy physical offset or whole-image
         * digest. An unexpected loss of verified state is fail-closed. */
        if(s->live[i].mapped||s->live[i].pins)return WILL_ERR_IO;
        uint8_t *scratch=footer_scratch();if(!scratch)return WILL_ERR_NO_SPACE;
        will_code_page_t bound;
        will_status_t rc=footer_bound_page(s->footer_manifest,p,&bound)?
            will_wcode_footer_verify(&s->io,slot_offset(s,(unsigned)i),&bound,scratch):WILL_ERR_IO;
        free(scratch);s->stats.verify_us+=now_us()-started;
        if(rc==WILL_OK){s->live[i].verified=true;return WILL_OK;}
        if(rc!=WILL_ERR_REJECTED)return rc;
        uint64_t bit=UINT64_C(1)<<i;s->footer_quarantine|=bit;s->durable_used&=~bit;
        *record_at(s,i)=(record_t){0};s->live[i]=(live_t){0};s->phase[i]=SLOT_FREE;
        s->stats.corrupt++;return WILL_ERR_NOT_FOUND;
    }
    verification_t result = verify(s, i, p->unit.sha256);
    s->stats.verify_us += now_us() - started;
    if (result == VALID) {
        s->live[i].verified = true;
        return WILL_OK;
    }
    if (result != HASH_MISMATCH) return WILL_ERR_IO;
    will_wcode_preerase_discard(s);
    s->index.slot[i].id = 0;
    s->live[i] = (live_t){0};
    return WILL_ERR_NOT_FOUND;
}
static will_status_t publish_local(will_code_space_t *s,const will_code_page_t *p) {
    unsigned i=(unsigned)(p-s->manifest->pages);
    local_t *l=s->local+i;
    if(l->mapped) {
        ++l->pins; ++s->stats.mapping_hits; ++s->stats.local_xip_hits;
        return WILL_OK;
    }
    if(!local_room(s)) {
        for(unsigned j=0;j<slot_count(s);j++) if(s->live[j].mapped&&!s->live[j].pins) {
            if(!detach(s,j)) return WILL_ERR_IO;
            break;
        }
    }
    if(s->mapped>=s->io.mappings) return WILL_ERR_NO_SPACE;
    if(!s->io.map_local_rx(s->io.ctx,l->source,PAGE,p->unit.logical_address)) return WILL_ERR_IO;
    l->mapped=true; l->pins=1; ++s->mapped; ++s->stats.local_xip_maps;
    return WILL_OK;
}
static will_status_t publish_mapping(will_code_space_t *s, int i,
                                     const will_code_page_t *p, bool repeat) {
    live_t *l = s->live + i;
    if (l->mapped)
        s->stats.mapping_hits++;
    else if (s->io.mappings) {
        s->stats.faults++;
        if (repeat)
            s->stats.flash_hits++;
        (void)local_room(s);
        const unsigned slots=slot_count(s);
        for(unsigned k=0;s->mapped>=s->io.mappings&&k<2*slots;k++) {
            unsigned j=s->hand++%slots;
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
        bool mapped = s->io.map_rx(s->io.ctx, slot_offset(s,(unsigned)i), p->unit.logical_address);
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
static will_code_pull_plan_t resolve_transfer_plan(const will_wcode_loader_config_t *c,
                                                    const will_code_page_t *p) {
    will_code_pull_plan_t plan = c->planner ? c->planner(c->ctx, p, true)
                                             : (will_code_pull_plan_t){0};
    if (plan.batch) return plan;
    unsigned n = c->batch ? c->batch(c->ctx, p) : 0;
    return (will_code_pull_plan_t){.batch = n ? (n > 8192 ? 8192 : n) : 4096};
}
static will_status_t acquire_slow(will_code_space_t *s, uintptr_t pc,
                                  const will_wcode_loader_config_t *c,
                                  const will_code_pull_plan_t *fixed) {
    uint64_t start = now_us();
    const will_code_page_t *p = will_wcode_lookup(s->manifest, pc);
    if (!p) return WILL_ERR_NOT_FOUND;
    if (fixed && !plan_valid(fixed, p->unit.byte_size)) return WILL_ERR_INVALID;
    if(s->local && s->local[p-s->manifest->pages].source)
        return publish_local(s,p);
    int i = lookup_resident(s, p);
    s->stats.lookup_us += now_us() - start;
    will_status_t rc = verify_local_slot(s, i, p);
    if (rc == WILL_OK) return publish_mapping(s, i, p, true);
    if (rc != WILL_ERR_NOT_FOUND) return rc;
    if (!s->durable_known) return WILL_ERR_IO;
    bool whole=s->footer&&!fixed&&c->whole_pull;
    will_code_pull_plan_t plan={0};
    if(!whole) {
        start=now_us();
        plan=fixed?*fixed:resolve_transfer_plan(c,p);
        if(!fixed)s->stats.plan_wait_us+=now_us()-start;
        if(!plan_valid(&plan,p->unit.byte_size))return WILL_ERR_INVALID;
    }
    if(s->footer) {
        rc=install_footer_page(s,p,c,whole?NULL:&plan,&i);
        if(rc){s->stats.install_failure_count++;return rc;}
        s->stats.install_success_count++;return publish_mapping(s,i,p,false);
    }
    begin_bounce(s);
    rc = install_remote_page(s, p, c->pull, c->ctx, &plan,
        c->async_pull.begin && c->async_pull.finish ? &c->async_pull : NULL, &i);
#if WILL_WCODE_DMA_ENABLED
    /* A timed-out DMA is retained; never free its buffers early. The
     * retryable cleanup gate below fences future mutating operations. */
    if (!end_bounce(s) && rc == WILL_OK) rc = WILL_ERR_BUSY;
#else
    free(s->bounce);
    s->bounce = NULL;
#endif
    if (rc) {
        /* A failed install never publishes a spare. An uncertain index
         * still fences all future mutations until reopen. */
        for (unsigned j = 0; j < N; ++j)
            if (s->phase[j] == SLOT_WRITING || s->phase[j] == SLOT_VERIFYING)
                s->phase[j] = SLOT_FREE;
        ++s->stats.install_failure_count;
        return rc;
    }
    ++s->stats.install_success_count;
    return publish_mapping(s, i, p, false);
}
static will_status_t acquire(will_code_space_t *s, uintptr_t pc,
                             const will_wcode_loader_config_t *c,
                             const will_code_pull_plan_t *fixed) {
#if WILL_WCODE_DMA_ENABLED
    if (s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    /* A verified, live mapping still needs the same manifest identity and
     * fixed plan validation as every other acquire. It needs no clock read,
     * digest, planner, I/O, or remap. Preserve the existing hit and pin path.
     * Single loader ownership means the probe cannot race a detach. */
    if (s->mapped) {
        const will_code_page_t *p = will_wcode_lookup(s->manifest, pc);
        if (p && (!fixed || plan_valid(fixed, p->unit.byte_size))) {
            if(s->local && s->local[p-s->manifest->pages].source)
                return publish_local(s,p);
            int i = lookup_resident(s, p);
            if (i>=0 && s->live[i].verified && s->live[i].mapped)
                return publish_mapping(s, i, p, true);
        }
    }
    /* Measure the complete slow path (including errors) rather than charging
     * timer reads to every mapped hit. A cold lookup is timed here, after
     * the optional, untimed mapping probe above. */
    if (fixed) return acquire_slow(s, pc, c, fixed);
    uint64_t start = now_us();
    will_status_t rc = acquire_slow(s, pc, c, NULL);
    s->stats.fault_total_us += now_us() - start;
    return rc;
}
will_status_t will_wcode_acquire_lazy(will_code_space_t *s, uintptr_t pc,
                                      const will_wcode_loader_config_t *c) {
    if (!s || !c) return WILL_ERR_INVALID;
    return acquire(s, pc, c, NULL);
}
will_status_t will_wcode_acquire_page_planned(will_code_space_t *s, uintptr_t pc,
    will_code_pull_t pull, void *ctx, const will_code_pull_plan_t *plan,
    const will_code_pull_async_t *async_pull) {
    if (!s || !plan) return WILL_ERR_INVALID;
    will_wcode_loader_config_t c = {.pull = pull, .ctx = ctx};
    if (async_pull) c.async_pull = *async_pull;
    return acquire(s, pc, &c, plan);
}
will_status_t will_wcode_release_page(will_code_space_t *s, uintptr_t pc) {
    const will_code_page_t *p = s ? will_wcode_lookup(s->manifest, pc) : NULL;
    if(p&&s->local&&s->local[p-s->manifest->pages].source) {
        local_t *l=s->local+(p-s->manifest->pages);
        if(!l->pins) return WILL_ERR_INVALID;
        --l->pins; return WILL_OK;
    }
#ifdef WILL_CODE_HOT_COMPARE
    if(compare_old) {
        for(unsigned i=0;p&&i<slot_count(s);i++)
            if(matches(record_const(s,i),p)&&s->live[i].pins) {
                s->live[i].pins--;
                return WILL_OK;
            }
        return WILL_ERR_INVALID;
    }
#endif
    const unsigned slots=p?slot_count(s):0;
    for(unsigned i=0;i<slots;i++)
        if(matches(record_const(s,i),p)&&s->live[i].pins) {
            s->live[i].pins--;
            return WILL_OK;
        }
    return WILL_ERR_INVALID;
}
static will_status_t footer_evict(will_code_space_t *s,unsigned i) {
    uint64_t bit=UINT64_C(1)<<i;
    if(s->footer_conflicts&bit)return WILL_ERR_BUSY;
    if(!detach(s,i))return WILL_ERR_BUSY;
    uint8_t *scratch=footer_scratch();if(!scratch)return WILL_ERR_NO_SPACE;
    /* Mapping and all pins absent; quarantine before uncertain retirement. */
    s->footer_quarantine|=bit;s->durable_used&=~bit;
    *record_at(s,i)=(record_t){0};s->live[i]=(live_t){0};s->phase[i]=SLOT_FREE;
    bool ok=footer_clear_marker(s,i)&&footer_erase_verified(s,i,scratch);
    free(scratch);if(!ok)return WILL_ERR_IO;
    footer_finish_reclaim(s,i);s->stats.evictions++;return WILL_OK;
}
will_status_t will_wcode_footer_reclaim_old(will_code_space_t *s,
    const will_code_footer_manifest_t *prior,unsigned i) {
    if(!s||!s->footer_lru||i>=s->footer_slots||
       !will_wcode_footer_manifest_valid(prior)||
       !memcmp(prior->sha256,s->footer_manifest->sha256,32))return WILL_ERR_INVALID;
    uint64_t bit=UINT64_C(1)<<i;
    if(!(s->footer_quarantine&bit)||(s->durable_used&bit)||s->live[i].pins||s->live[i].mapped)
        return WILL_ERR_BUSY;
    uint8_t *scratch=footer_scratch();if(!scratch)return WILL_ERR_NO_SPACE;
    if(!s->io.read(s->io.ctx,slot_offset(s,i),scratch,PAGE)){free(scratch);return WILL_ERR_IO;}
    uintptr_t va=(uintptr_t)will_read_le(scratch+WILL_FOOTER_OFFSET+80,4);
    const will_code_page_t *old=will_wcode_lookup(prior->manifest,va);
    will_code_page_t bound;
    if(!old||!footer_bound_page(prior,old,&bound)){free(scratch);return WILL_ERR_REJECTED;}
    bool retired=will_wcode_footer_validate_retired_image(&bound,scratch)==WILL_OK;
    if(!retired){
        if(will_wcode_footer_validate_image(&bound,scratch)!=WILL_OK){free(scratch);return WILL_ERR_REJECTED;}
        const will_code_page_t *now=will_wcode_lookup(s->manifest,va);
        if(!now||now->unit.version<=old->unit.version){free(scratch);return WILL_ERR_STALE;}
        int j=lookup_resident(s,now);
        if(j<0||!s->live[j].verified||!(s->durable_used&(UINT64_C(1)<<j))){
            free(scratch);return WILL_ERR_BUSY;
        }
        if(!footer_clear_marker(s,i)){free(scratch);return WILL_ERR_IO;}
    }
    if(!footer_erase_verified(s,i,scratch)){free(scratch);return WILL_ERR_IO;}
    free(scratch);footer_finish_reclaim(s,i);return WILL_OK;
}
will_status_t will_wcode_evict_page(will_code_space_t *s, uint32_t id) {
#if WILL_WCODE_DMA_ENABLED
    if (s && s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    if(s&&s->local) for(unsigned j=0;j<s->manifest->count;j++)
        if(s->local[j].source&&s->manifest->pages[j].unit.id==id) {
            if(!detach_local(s,j)) return WILL_ERR_BUSY;
            s->local[j].source=NULL; return WILL_OK;
        }
    if (s && !s->durable_known) return WILL_ERR_IO;
    for(unsigned i=0;s&&id&&i<slot_count(s);i++)
        if(record_const(s,i)->id==id) {
            if(s->footer)return footer_evict(s,(unsigned)i);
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
#if WILL_WCODE_DMA_ENABLED
    if (s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    for(unsigned i=0;i<slot_count(s);i++)
        if(s->live[i].pins)
            return WILL_ERR_BUSY;
    if(s->local) for(unsigned j=0;j<s->manifest->count;j++)
        if(s->local[j].pins) return WILL_ERR_BUSY;
    if(s->local) for(unsigned j=0;j<s->manifest->count;j++)
        if(!detach_local(s,j)) return WILL_ERR_IO;
    for(unsigned i=0;i<slot_count(s);i++)
        if(!detach(s,i))
            return WILL_ERR_IO;
    free(s->local);
    free(s);
    return WILL_OK;
}
will_code_stats_t will_wcode_stats(const will_code_space_t *s) {
    will_code_stats_t st=s->stats;
    if(s->footer){st.footer_slots=s->footer_slots;
        st.footer_quarantined=(unsigned)__builtin_popcountll(s->footer_quarantine);
        st.footer_conflict_count=(unsigned)__builtin_popcountll(s->footer_conflicts);
        st.footer_live_slots=(unsigned)__builtin_popcountll(s->durable_used);
        st.footer_free_slots=footer_free_count(s);
        st.footer_pending_slots=(unsigned)__builtin_popcountll(s->footer_pending);
        st.footer_retired_slots=(unsigned)__builtin_popcountll(s->footer_retired);
        st.footer_duplicate_slots=(unsigned)__builtin_popcountll(s->footer_duplicates);}
    return st;
}
will_status_t will_wcode_unmap_idle(will_code_space_t *s) {
    if (!s)
        return WILL_ERR_INVALID;
#if WILL_WCODE_DMA_ENABLED
    if (s->dma && !end_bounce(s)) return WILL_ERR_BUSY;
#endif
    if(s->local) for(unsigned j=0;j<s->manifest->count;j++)
        if(!s->local[j].pins&&!detach_local(s,j)) return WILL_ERR_IO;
    for(unsigned i=0;i<slot_count(s);i++)
        if(!s->live[i].pins&&!detach(s,i))
            return WILL_ERR_IO;
    return WILL_OK;
}

unsigned will_wcode_pin_mapped(will_code_space_t *s, uintptr_t *held,
                               unsigned capacity) {
    if (!s || !held || capacity < s->mapped)
        abort();
    unsigned n = 0;
    if(s->local) for(unsigned j=0;j<s->manifest->count;j++) {
        if(!s->local[j].mapped) continue;
        if(n>=capacity)abort();
        held[n++]=s->manifest->pages[j].unit.logical_address;
        ++s->local[j].pins;
    }
    for(unsigned i=0;i<slot_count(s);i++) {
        if(!s->live[i].mapped)continue;
        if(n>=capacity)abort();
        held[n++]=record_const(s,i)->base;
        s->live[i].pins++;
    }
    if(n!=s->mapped)abort();
    return n;
}
