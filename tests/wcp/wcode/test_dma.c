#define _POSIX_C_SOURCE 200809L
#include "willos/wcode/pages.h"
#include "dma_bounce.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { P = WILL_CODE_SIZE, B = WILL_CODE_BASE, N = P-3 };
static uint8_t flash[16*P], image[P];
static bool gate, late, fail_open, fail_alloc, reject, gate_denied, corrupt;
static unsigned submits, completions, maps, flash_io, begins, finishes, writes;
static void *space_mem;
static size_t space_size;
static struct will_wcode_dma {
    bool active;
    void *dst;
    const void *src;
    size_t n;
} driver;
static uint8_t pending_src[WILL_WCODE_DMA_BANK];

static size_t round64(size_t n) {
    return (n + WILL_WCODE_DMA_ALIGN-1) & ~(size_t)(WILL_WCODE_DMA_ALIGN-1);
}
void *will_wcode_dma_space_alloc(size_t n) {
    space_mem = aligned_alloc(WILL_WCODE_DMA_ALIGN, round64(n));
    if (space_mem) memset(space_mem, 0, n);
    space_size = n;
    return space_mem;
}
void *will_wcode_dma_bounce_alloc(size_t n) {
    assert(n == 2 * WILL_WCODE_DMA_BANK);
    return fail_alloc ? NULL : aligned_alloc(WILL_WCODE_DMA_ALIGN, round64(n));
}
bool will_wcode_dma_source(const void *p, size_t n) {
    uintptr_t v = (uintptr_t)p, base = (uintptr_t)space_mem;
    return v >= base && n && n <= space_size && v-base <= space_size-n;
}
will_wcode_dma_t *will_wcode_dma_open(void) {
    assert(!driver.active && !gate);
    if (fail_open) return NULL;
    driver.active = true;
    return &driver;
}
bool will_wcode_dma_submit(will_wcode_dma_t *d, void *dst,
                                           const void *src, size_t n) {
    assert(d == &driver && driver.active && !gate && !driver.n);
    assert(will_wcode_dma_source(src,n) && n >= WILL_WCODE_DMA_MIN && n < WILL_WCODE_DMA_BANK);
    assert(!(((uintptr_t)dst | (uintptr_t)src | n) & (WILL_WCODE_DMA_ALIGN-1)));
    if (reject || gate_denied) return false;
    ++submits;
    gate = true;
    d->dst = dst; d->src = src; d->n = n;
    memcpy(pending_src, src, n);
    return true;
}
static void complete_late(void);
bool will_wcode_dma_wait(will_wcode_dma_t *d) {
    assert(gate && d->n);
    if (late) return false;
    void *dst = d->dst;
    complete_late();
    if (corrupt) ((uint8_t*)dst)[0] ^= 1;
    return true;
}
static void complete_late(void) {
    assert(gate && driver.active && driver.n);
    /* ASan catches an early free; equality catches early source reuse. */
    assert(!memcmp(driver.src,pending_src,driver.n));
    memcpy(driver.dst,driver.src,driver.n);
    driver.n=0;
    gate=false;
    ++completions;
}
bool will_wcode_dma_poll(will_wcode_dma_t *d) {
    assert(d == &driver && driver.active);
    return !gate;
}
bool will_wcode_dma_close(will_wcode_dma_t *d) {
    assert(d == &driver && driver.active && !gate && !driver.n);
    driver.active=false;
    return true;
}

static bool rd(void *c,unsigned a,void *p,size_t n) {
    (void)c;
    assert(!gate && a<=sizeof flash && n<=sizeof flash-a);
    ++flash_io;
    memcpy(p,flash+a,n);
    return true;
}
static bool wr(void *c,unsigned a,const void *p,size_t n) {
    (void)c;
    assert(!gate && a<=sizeof flash && n<=sizeof flash-a);
    ++flash_io;
    if(a>=P) ++writes;
    for(size_t i=0;i<n;i++) assert((flash[a+i]&((const uint8_t*)p)[i])==((const uint8_t*)p)[i]);
    memcpy(flash+a,p,n);
    return true;
}
static bool erase(void *c,unsigned a,size_t n) {
    (void)c;
    assert(!gate && a<=sizeof flash && n<=sizeof flash-a);
    ++flash_io;
    memset(flash+a,255,n);
    return true;
}
static bool map(void *c,unsigned a,uintptr_t pc) {
    (void)c;
    assert(!gate && pc==B && !memcmp(flash+a,image,P));
    ++maps;
    return true;
}
static bool unmap(void *c,uintptr_t pc) {(void)c; assert(!gate && pc==B); return true;}
static will_status_t pull(void *c,const will_code_page_t *p,unsigned off,void *out,unsigned n) {
    (void)c;
    assert(p->unit.id==1 && off+n<=N);
    memcpy(out,image+off,n);
    return WILL_OK;
}
static uint8_t *net_dst;
static unsigned net_off, net_len;
static will_status_t begin(void *c,const will_code_page_t *p,unsigned off,void *out,unsigned n) {
    (void)c;
    assert(!net_dst && p->unit.id==1 && off+n<=N);
    ++begins;
    net_dst=out; net_off=off; net_len=n;
    return WILL_OK;
}
static will_status_t finish(void *c) {
    (void)c;
    assert(net_dst);
    /* On timeout, pending network work is drained into a distinct
     * buffer; it must never overwrite the quarantined DMA source. */
    if (gate) assert(!will_wcode_dma_source(net_dst,net_len));
    memcpy(net_dst,image+net_off,net_len);
    net_dst=NULL;
    ++finishes;
    return WILL_OK;
}
static const will_code_pull_async_t async_pull={begin,finish};
static const will_code_backend_t io={NULL,rd,wr,erase,map,unmap,1,NULL,NULL};
static will_code_page_t page;
static const will_code_manifest_t manifest={.pages=&page,.count=1};
static const will_code_write_options_t options={.write_quantum=1024,.bounce_bytes=1024,.preerase=true};

static will_code_space_t *fresh(void) {
    assert(!gate && !driver.active && !net_dst);
    memset(flash,255,sizeof flash);
    submits=completions=maps=flash_io=begins=finishes=writes=0;
    will_code_space_t *s=will_wcode_open(&manifest,io);
    assert(s && will_wcode_configure_io(s,&options)==WILL_OK);
    return s;
}
static unsigned success(bool expect_dma) {
    will_code_space_t *s=fresh();
    assert(will_wcode_acquire_page_async(s,B,pull,NULL,8184,&async_pull)==WILL_OK);
    assert(will_wcode_release_page(s,B)==WILL_OK);
    will_code_stats_t st=will_wcode_stats(s);
    assert(st.downloads==1 && st.pipeline_pages==1 && st.bytes==N && st.bounce_bytes==P);
    assert(st.dma_bytes+st.dma_fallback_bytes==st.bounce_bytes);
    assert(st.dma_completed==st.dma_submitted && st.dma_completed==completions);
    assert(st.dma_submitted==submits && !st.dma_timeouts && !gate && !driver.active);
    assert(maps==1 && begins==finishes);
    if(expect_dma) assert(st.dma_eligible==1 && st.dma_submitted==8 && st.dma_bytes==8*4032 && st.dma_fallback_bytes>0);
    else assert(st.dma_bytes==0 && st.dma_fallback_bytes==P);
    if(fail_open || fail_alloc) assert(st.dma_setup_failures==1);
    if(reject || gate_denied) assert(st.dma_submit_failures>0);
    unsigned calls=writes;
    assert(will_wcode_close(s)==WILL_OK);
    s=will_wcode_open(&manifest,io);
    assert(s && will_wcode_acquire_page(s,B,NULL,NULL,4096)==WILL_OK);
    assert(will_wcode_release_page(s,B)==WILL_OK && will_wcode_close(s)==WILL_OK);
    return calls;
}
int main(void) {
    for(unsigned i=0;i<N;++i) image[i]=(uint8_t)(3*i+1);
    page.unit=(will_code_unit_t){.id=1,.provider=2,.abi=1,.version=1,.logical_address=B,.byte_size=N};
    SHA256(image,sizeof image,page.unit.sha256);
    unsigned baseline=success(true);
    fail_open=true; assert(success(false)==baseline); fail_open=false;
    fail_alloc=true; assert(success(false)==baseline); fail_alloc=false;
    reject=true; assert(success(false)==baseline); reject=false;
    gate_denied=true; assert(success(false)==baseline); gate_denied=false;
    puts("PASS exact DMA bytes + CPU tails; allocation/driver/submit/gate rejection fallback, unchanged write calls");

    late=true;
    will_code_space_t *s=fresh();
    assert(will_wcode_acquire_page_async(s,B,pull,NULL,8184,&async_pull)==WILL_ERR_TIMEOUT);
    will_code_stats_t st=will_wcode_stats(s);
    assert(gate && driver.active && driver.n && begins==2 && finishes==2);
    assert(st.dma_submitted==1 && st.dma_timeouts==1 && !st.dma_completed);
    assert(!maps && !writes && !st.downloads && !st.install_success_count);
    unsigned before=flash_io;
    assert(will_wcode_dma_quiesce(s)==WILL_ERR_BUSY);
    assert(will_wcode_acquire_page(s,B,pull,NULL,4096)==WILL_ERR_BUSY);
    assert(will_wcode_configure_io(s,&options)==WILL_ERR_BUSY);
    assert(will_wcode_preerase_step(s,true,true,false)==WILL_ERR_BUSY);
    assert(will_wcode_evict_page(s,1)==WILL_ERR_BUSY);
    assert(will_wcode_unmap_idle(s)==WILL_ERR_BUSY);
    assert(will_wcode_close(s)==WILL_ERR_BUSY && flash_io==before);
    complete_late();
    assert(will_wcode_dma_quiesce(s)==WILL_OK);
    assert(will_wcode_close(s)==WILL_OK && !gate && !driver.active);
    late=false;
    s=will_wcode_open(&manifest,io);
    assert(s && will_wcode_acquire_page(s,B,NULL,NULL,4096)==WILL_ERR_OFFLINE);
    assert(!maps && will_wcode_close(s)==WILL_OK);
    puts("PASS pending timeout quarantines source/bounce/driver, drains network and fences Flash/close until delayed completion");

    corrupt=true;
    s=fresh();
    assert(will_wcode_acquire_page_async(s,B,pull,NULL,8184,&async_pull)==WILL_ERR_REJECTED);
    assert(!maps && !gate && !driver.active && will_wcode_stats(s).corrupt==1);
    assert(will_wcode_close(s)==WILL_OK);
    puts("PASS DMA data corruption fails whole-page digest before publication");
    return 0;
}
