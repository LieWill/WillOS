#ifndef ESP_PLATFORM
#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "willos/mm/page_pool.h"
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
#include "willos/mm/pair_guard.h"
#endif
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

enum { GROUP_BYTES = WILL_POOL_PAGE_BYTES * WILL_POOL_SEGMENT_PAGES };
static bool bit(const will_pool_bitmap_t *map, unsigned page) {
    return (map->words[page / 32] & (UINT32_C(1) << (page % 32))) != 0;
}
static void set(will_pool_bitmap_t *map, unsigned page, bool value) {
    uint32_t mask = UINT32_C(1) << (page % 32);
    if (value) map->words[page / 32] |= mask;
    else map->words[page / 32] &= ~mask;
}
bool will_page_pool_test(const will_pool_bitmap_t *map, unsigned page) {
    return map && page < WILL_POOL_PAGES && bit(map, page);
}
unsigned will_page_pool_count(const will_pool_bitmap_t *map) {
    unsigned n = 0;
    for (unsigned i = 0; map && i < WILL_POOL_PAGES / 32; ++i)
        n += (unsigned)__builtin_popcount(map->words[i]);
    return n;
}
bool will_page_pool_guarded_range(const will_page_pool_t *p){
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
 return will_pair_guard_range(p);
#else
 (void)p;return false;
#endif
}
bool will_page_pool_end_scope(will_page_pool_t *p){
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
 if(will_pair_guard_range(p))return will_pair_guard_end_scope(p);
#endif
 (void)p;return true;
}
bool will_page_pool_fixture(const will_page_pool_t *p) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return will_pair_guard_bound(p);
#elif !defined(ESP_PLATFORM) && defined(WILL_TEST_HYBRID_FIXTURE)
    return p && p->guarded_application;
#else
    (void)p;return false;
#endif
}
bool will_page_pool_fixture_page(const will_page_pool_t *p,unsigned page){
    return page<WILL_POOL_PAGES && (will_page_pool_guarded_range(p) || (page==0 && will_page_pool_fixture(p)));
}
bool will_page_pool_single_guarded(const will_page_pool_t *p) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return will_pair_guard_single(p);
#else
    (void)p;return false;
#endif
}
bool will_page_pool_single_page(const will_page_pool_t *p,unsigned page){
    return page<WILL_POOL_PAGES && (will_page_pool_guarded_range(p) || (page==0 && will_page_pool_single_guarded(p)));
}
static uint8_t *where(will_page_pool_t *p, unsigned page) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_page_pool_single_page(p,page))return will_pair_guard_addr(p,page);
#endif
    return p->groups[page / WILL_POOL_SEGMENT_PAGES] +
           (page % WILL_POOL_SEGMENT_PAGES) * WILL_POOL_PAGE_BYTES;
}
static bool resident(const will_page_pool_t *p, unsigned group) {
    for (unsigned i = 0; i < WILL_POOL_RESIDENT_SEGMENTS; ++i)
        if (p->resident[i] == group) return true;
    return false;
}
static void refresh(will_page_pool_t *p, unsigned group, bool mapped) {
    if (group >= WILL_POOL_GROUPS) return;
    unsigned base = group * WILL_POOL_SEGMENT_PAGES;
    for (unsigned i = 0; i < WILL_POOL_SEGMENT_PAGES; ++i)
        set(&p->mapped, base+i, mapped && bit(&p->valid, base+i));
}
bool will_page_pool_open(will_page_pool_t *p) {
    if (!p || p->groups[0]) return false;
    *p = (will_page_pool_t){0};
    memset(p->resident, WILL_POOL_NO_GROUP, sizeof(p->resident));
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_pair_guard_range_prepared()){
        if(!will_pair_guard_bind(p))return false;
        for(unsigned i=0;i<WILL_POOL_GROUPS;i++)p->groups[i]=will_pair_guard_addr(p,i*WILL_POOL_SEGMENT_PAGES);
        return true;
    }
#endif
    for (unsigned i = 0; i < WILL_POOL_GROUPS; ++i) {
#ifdef ESP_PLATFORM
        p->groups[i] = heap_caps_calloc(1, GROUP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
        p->groups[i] = calloc(1, GROUP_BYTES);
#endif
        if (!p->groups[i]) {
            will_page_pool_close(p);
            return false;
        }
    }
    return true;
}
bool will_page_pool_guarded(const will_page_pool_t *p) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return will_pair_guard_bound(p);
#elif defined(ESP_PLATFORM)
    (void)p;
    return false;
#else
    return p && p->guarded_application;
#endif
}
bool will_page_pool_enable_guarded(will_page_pool_t *p) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return p && p->groups[0] && !will_page_pool_count(&p->allocated) && will_pair_guard_bind(p);
#elif defined(ESP_PLATFORM)
    (void)p;
    return false;
#else
    if (!p || !p->groups[0] || p->guarded_application ||
        will_page_pool_count(&p->allocated) || sysconf(_SC_PAGESIZE) != WILL_POOL_PAGE_BYTES)
        return false;
    const size_t size = WILL_POOL_PAGES * WILL_POOL_PAGE_BYTES;
    int fd = memfd_create("will-peer-pool", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, size)) { close(fd); return false; }
    uint8_t *storage = mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    uint8_t *app = mmap(NULL,size,PROT_NONE,MAP_SHARED,fd,0);
    close(fd);
    if (storage == MAP_FAILED || app == MAP_FAILED) {
        if (storage != MAP_FAILED) munmap(storage,size);
        if (app != MAP_FAILED) munmap(app,size);
        return false;
    }
    will_page_pool_close(p);
    memset(p->resident, WILL_POOL_NO_GROUP, sizeof(p->resident));
    p->guarded_storage=storage;
    p->guarded_application=app;
    for (unsigned i=0;i<WILL_POOL_GROUPS;++i) p->groups[i]=storage+i*GROUP_BYTES;
    return true;
#endif
}
void *will_page_pool_guard_address(const will_page_pool_t *p, unsigned page) {
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    return will_pair_guard_addr(p,page);
#elif !defined(ESP_PLATFORM)
#ifdef WILL_TEST_HYBRID_FIXTURE
    if(will_page_pool_fixture(p)&&page!=0)return NULL;
#endif
    if (will_page_pool_guarded(p) && page<WILL_POOL_PAGES)
        return p->guarded_application + page*WILL_POOL_PAGE_BYTES;
#else
    (void)p; (void)page;
#endif
    return NULL;
}
bool will_page_pool_grant(will_page_pool_t *p, unsigned page) {
    if (!will_page_pool_test(p ? &p->valid : NULL,page)) return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (will_page_pool_fixture_page(p,page)) return will_pair_guard_copy(p,page,where(p,page),true);
#elif !defined(ESP_PLATFORM)
    void *app=will_page_pool_guard_address(p,page);
    if (app) return mprotect(app,WILL_POOL_PAGE_BYTES,PROT_READ|PROT_WRITE)==0;
#endif
    return true;
}
bool will_page_pool_revoke(will_page_pool_t *p, unsigned page) {
    if (!p || page>=WILL_POOL_PAGES) return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if (will_page_pool_fixture_page(p,page)) return will_pair_guard_copy(p,page,where(p,page),false);
#elif !defined(ESP_PLATFORM)
    void *app=will_page_pool_guard_address(p,page);
    if (app) return mprotect(app,WILL_POOL_PAGE_BYTES,PROT_NONE)==0;
#endif
    return true;
}
const uint8_t *will_page_pool_frozen_data(will_page_pool_t *p, unsigned page) {
    if (!p || !p->groups[0] || !will_page_pool_test(&p->allocated,page) ||
        will_page_pool_test(&p->valid,page) || will_page_pool_test(&p->needs_full,page)) return NULL;
    /* Never expose a naked, currently denied application pointer to old callers. */
    if(will_page_pool_single_page(p,page)) return NULL;
    return where(p,page);
}
bool will_page_pool_snapshot_into(will_page_pool_t *p,unsigned page,void *private_buffer){
    if(!private_buffer || !p || !p->groups[0] || page>=WILL_POOL_PAGES ||
       !will_page_pool_test(&p->allocated,page) || will_page_pool_test(&p->valid,page) ||
       will_page_pool_test(&p->needs_full,page))return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_page_pool_single_page(p,page))
        return will_pair_guard_single_bytes(p,page,private_buffer,false);
#endif
    memcpy(private_buffer,where(p,page),WILL_POOL_PAGE_BYTES);return true;
}
bool will_page_pool_store_staged(will_page_pool_t *p,unsigned page,
                                uint8_t *stage,const void *bytes,size_t count) {
    if (!stage || !bytes || count!=WILL_POOL_PAGE_BYTES || !p ||
        page>=WILL_POOL_PAGES || !will_page_pool_test(&p->allocated,page) ||
        will_page_pool_test(&p->valid,page) || where(p,page)!=stage) return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_page_pool_single_page(p,page)){
        if(!will_pair_guard_single_bytes(p,page,(void*)bytes,true))return false;
    }else
#endif
    memcpy(stage,bytes,count);
    set(&p->needs_full,page,false);
    return true;
}
void will_page_pool_close(will_page_pool_t *p) {
    if (!p) return;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    bool range=will_pair_guard_range(p);
    will_pair_guard_close(p);
    if(range){*p=(will_page_pool_t){0};return;}
#elif !defined(ESP_PLATFORM)
    if (p->guarded_storage) {
        const size_t size=WILL_POOL_PAGES*WILL_POOL_PAGE_BYTES;
        if (munmap(p->guarded_application,size)) abort();
        memset(p->guarded_storage,0,size);
        if (munmap(p->guarded_storage,size)) abort();
        *p=(will_page_pool_t){0};
        return;
    }
#endif
    for (unsigned i = 0; i < WILL_POOL_GROUPS; ++i) {
        if (p->groups[i]) {
            memset(p->groups[i], 0, GROUP_BYTES);
            free(p->groups[i]);
        }
    }
    *p = (will_page_pool_t){0};
}
uint8_t *will_page_pool_reserve(will_page_pool_t *p, unsigned page) {
    if (!p || !p->groups[0] || page >= WILL_POOL_PAGES || bit(&p->allocated, page))
        return NULL;
    uint8_t *data = where(p, page);
    if(!data)return NULL;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_page_pool_single_page(p,page)){
        if(!will_pair_guard_single_bytes(p,page,NULL,true))return NULL;
    }else
#endif
    memset(data, 0, WILL_POOL_PAGE_BYTES);
    set(&p->allocated, page, true);
    set(&p->needs_full, page, false);
    return data;
}
uint8_t *will_page_pool_reserve_full(will_page_pool_t *p,unsigned page){
    if(!will_page_pool_guarded_range(p))return will_page_pool_reserve(p,page);
    if(!p || !p->groups[0] || page>=WILL_POOL_PAGES || bit(&p->allocated,page) ||
       bit(&p->valid,page) || bit(&p->needs_full,page))return NULL;
    uint8_t *data=where(p,page);
    /* Reserve identity, not readable bytes. DENY first, independent of
     * what the allocator or a previous failed operation left in the slot. */
    if(!data || !will_page_pool_revoke(p,page))return NULL;
    set(&p->needs_full,page,true);
    set(&p->allocated,page,true);
    return data;
}
void will_page_pool_release(will_page_pool_t *p, unsigned page, uint8_t *expected) {
    if (!p || page >= WILL_POOL_PAGES || !bit(&p->allocated, page) ||
        expected != where(p, page)) abort();
    will_page_pool_freeze(p, page);
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_page_pool_single_page(p,page)){
        if(!will_pair_guard_single_bytes(p,page,NULL,true))abort();
    }else
#endif
    memset(expected, 0, WILL_POOL_PAGE_BYTES);
    set(&p->dirty, page, false);
    set(&p->needs_full, page, false);
    set(&p->allocated, page, false);
    unsigned group = page / WILL_POOL_SEGMENT_PAGES;
    for (unsigned j = group * WILL_POOL_SEGMENT_PAGES;
         j < (group+1)*WILL_POOL_SEGMENT_PAGES; ++j)
        if (bit(&p->valid,j)) return;
    for (unsigned i = 0; i < WILL_POOL_RESIDENT_SEGMENTS; ++i)
        if (p->resident[i] == group) p->resident[i] = WILL_POOL_NO_GROUP;
}
void will_page_pool_publish(will_page_pool_t *p, unsigned page) {
    if (!p || page >= WILL_POOL_PAGES || !bit(&p->allocated, page) ||
        bit(&p->needs_full,page)) abort(); /* never expose partly overwritten stage */
    set(&p->valid, page, true);
    set(&p->mapped, page, resident(p, page / WILL_POOL_SEGMENT_PAGES));
}
void will_page_pool_freeze(will_page_pool_t *p, unsigned page) {
    if (!p || page >= WILL_POOL_PAGES || !bit(&p->allocated, page)) abort();
    /* Revoke hardware/software alias before invalidating the metadata.
     * If revoke fails we cannot safely transfer or release the bytes. */
    if (!will_page_pool_revoke(p,page)) abort();
    set(&p->valid, page, false);
    set(&p->mapped, page, false);
}
uint8_t *will_page_pool_access(will_page_pool_t *p, unsigned page, unsigned pinned_page) {
    if (!p || page >= WILL_POOL_PAGES || !bit(&p->valid, page)) return NULL;
    unsigned group = page / WILL_POOL_SEGMENT_PAGES;
    unsigned pin = pinned_page / WILL_POOL_SEGMENT_PAGES;
    unsigned slot = WILL_POOL_RESIDENT_SEGMENTS;
    for (unsigned i = 0; i < WILL_POOL_RESIDENT_SEGMENTS; ++i)
        if (p->resident[i] == group) { slot=i; break; }
    if (slot != WILL_POOL_RESIDENT_SEGMENTS) {
        ++p->hits;
    } else {
        ++p->misses;
        for (unsigned i = WILL_POOL_RESIDENT_SEGMENTS; i-- > 0;) {
            if (p->resident[i] == WILL_POOL_NO_GROUP) { slot=i; break; }
        }
        if (slot == WILL_POOL_RESIDENT_SEGMENTS) {
            for (unsigned i = WILL_POOL_RESIDENT_SEGMENTS; i-- > 0;)
                if (p->resident[i] != pin) { slot=i; break; }
        }
        if (slot == WILL_POOL_RESIDENT_SEGMENTS) return NULL;
        if (p->resident[slot] != WILL_POOL_NO_GROUP) {
            refresh(p, p->resident[slot], false);
            ++p->replacements;
        }
        refresh(p, group, true);
    }
    for (unsigned i = slot; i > 0; --i) p->resident[i] = p->resident[i-1];
    p->resident[0] = (uint8_t)group;
    if (!bit(&p->mapped, page) || p->resident[0] != group) abort();
    /* Resolve through the active segment translation, not a second copy. */
    return where(p,page);
}
void will_page_pool_dirty(will_page_pool_t *p, unsigned page) {
    if (!p || page >= WILL_POOL_PAGES || !bit(&p->valid, page)) abort();
    set(&p->dirty, page, true);
}

bool will_page_pool_copy_live(will_page_pool_t *p,unsigned page,uint32_t offset,void *private_buffer,size_t n,bool write){
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
 if(will_pair_guard_range(p))return will_pair_guard_copy_live(p,page,offset,private_buffer,n,write);
#endif
 (void)p;(void)page;(void)offset;(void)private_buffer;(void)n;(void)write;return false;
}

bool will_page_pool_private_buffer(const will_page_pool_t *p,const void *buffer,size_t n){
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
 if(will_pair_guard_range(p))return will_pair_guard_private_buffer(p,buffer,n);
#endif
 (void)p;(void)buffer;(void)n;return false;
}
