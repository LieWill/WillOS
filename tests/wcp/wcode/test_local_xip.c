#include "willos/wcode/pages.h"
#include <openssl/sha.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum { P=WILL_CODE_SIZE,B=WILL_CODE_BASE };
static _Alignas(P) unsigned char source[3][P];
static unsigned char flash[WILL_CODE_STORAGE_BYTES];
static bool live[32];
static unsigned writes,erases,pulls;
static bool rd(void *c,unsigned a,void *b,size_t n) { (void)c; assert(a+n<=sizeof flash); memcpy(b,flash+a,n); return true; }
static bool wr(void *c,unsigned a,const void *b,size_t n) { (void)c; assert(a+n<=sizeof flash);for(size_t j=0;j<n;j++)assert(flash[a+j]==255);memcpy(flash+a,b,n);++writes;return true; }
static bool erase(void *c,unsigned a,size_t n) { (void)c;assert(a%4096==0&&n%4096==0&&a+n<=sizeof flash);memset(flash+a,255,n);++erases;return true; }
static bool pm(uintptr_t v) { assert(v>=B&&v<B+32*P&&!(v%P));unsigned i=(v-B)/P;assert(!live[i]);live[i]=true;return true; }
static bool map(void *c,unsigned a,uintptr_t v) { (void)c;assert(a>=WILL_CODE_INDEX_BYTES&&a%P==0&&a+P<=sizeof flash);return pm(v); }
static bool unmap(void *c,uintptr_t v) { (void)c;unsigned i=(v-B)/P;assert(i<32&&live[i]);live[i]=false;return true; }
static bool valid(void *c,const void *s,size_t n) { (void)c;return n==P&&(s==source[0]||s==source[1]); }
static bool xmap(void *c,const void *s,size_t n,uintptr_t v) { assert(valid(c,s,n)); return pm(v); }
static will_status_t pull(void *c,const will_code_page_t *p,unsigned k,void *b,unsigned n) { (void)c;assert(p->unit.id==3&&k+n<=p->unit.byte_size);++pulls;memcpy(b,source[2]+k,n);return WILL_OK; }
int main(void) {
    memset(flash,255,sizeof flash);
    will_code_page_t page[3]={0};
    for(unsigned i=0;i<3;i++) {
        unsigned n=100+i;
        for(unsigned j=0;j<n;j++)source[i][j]=(unsigned char)(i+j+1);
        page[i].unit=(will_code_unit_t){.id=i+1,.version=1,.abi=1,.provider=i<2?2:1,
            .logical_address=B+i*P,.byte_size=n};
        assert(SHA256(source[i],P,page[i].unit.sha256));
    }
    will_code_manifest_t manifest={.pages=page,.count=3};
    will_code_backend_t io={.read=rd,.write=wr,.erase=erase,.map_rx=map,.unmap=unmap,
        .mappings=2,.validate_local=valid,.map_local_rx=xmap};
    will_code_space_t *s=will_wcode_open(&manifest,io);assert(s);
    will_code_page_t bad=page[0];bad.layout[5]^=1;
    assert(will_wcode_register_local_image(s,2,&bad,source[0],P)!=WILL_OK);
    assert(will_wcode_register_local_image(s,1,&page[0],source[0],P)!=WILL_OK);
    assert(will_wcode_register_local_image(s,2,&page[0],source[0]+1,P)!=WILL_OK);
    assert(will_wcode_register_local_image(s,2,&page[1],source[2],P)!=WILL_OK);
    source[0][P-1]=1;assert(will_wcode_register_local_image(s,2,&page[0],source[0],P)!=WILL_OK);source[0][P-1]=0;
    source[0][0]^=1;assert(will_wcode_register_local_image(s,2,&page[0],source[0],P)!=WILL_OK);source[0][0]^=1;
    assert(will_wcode_register_local_image(s,2,&page[0],source[0],P)==WILL_OK);
    assert(will_wcode_register_local_image(s,2,&page[1],source[1],P)==WILL_OK);
    assert(will_wcode_acquire_page(s,B,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_acquire_page(s,B+P,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_acquire_page(s,B,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_evict_page(s,1)==WILL_ERR_BUSY);
    assert(will_wcode_close(s)==WILL_ERR_BUSY);
    uintptr_t pins[2];assert(will_wcode_pin_mapped(s,pins,2)==2);
    assert(will_wcode_unmap_idle(s)==WILL_OK&&live[0]&&live[1]);
    for(unsigned i=0;i<2;i++)assert(will_wcode_release_page(s,pins[i])==WILL_OK);
    assert(will_wcode_release_page(s,B)==WILL_OK);
    assert(will_wcode_release_page(s,B)==WILL_OK);
    assert(will_wcode_release_page(s,B+P)==WILL_OK);
    assert(will_wcode_unmap_idle(s)==WILL_OK&&!live[0]&&!live[1]);
    assert(will_wcode_acquire_page(s,B,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_release_page(s,B)==WILL_OK);
    assert(will_wcode_evict_page(s,1)==WILL_OK&&!live[0]);
    will_code_stats_t st=will_wcode_stats(s);assert(st.local_xip_maps==3&&st.local_xip_hits==1&&writes==0&&erases==0&&pulls==0);
    assert(will_wcode_acquire_page(s,B+P,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_release_page(s,B+P)==WILL_OK);
    assert(will_wcode_acquire_page(s,B+2*P,pull,NULL,8184)==WILL_OK);
    assert(will_wcode_release_page(s,B+2*P)==WILL_OK);
    assert(will_wcode_close(s)==WILL_OK);
    for(unsigned i=0;i<32;i++)assert(!live[i]);
    assert(writes&&erases&&pulls==1);
    s=will_wcode_open(&manifest,io);assert(s);unsigned w=writes,e=erases;
    assert(will_wcode_acquire_page(s,B+2*P,NULL,NULL,8184)==WILL_OK);
    assert(will_wcode_release_page(s,B+2*P)==WILL_OK);
    assert(will_wcode_close(s)==WILL_OK&&writes==w&&erases==e&&pulls==1);
    printf("local_xip lifecycle, reject invalid source, zero mutation, remote cache+reopen PASS page=%u\n",P);
    return 0;
}
