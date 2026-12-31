#include "willos/wcode/pages.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>

enum { P=WILL_CODE_SIZE, I=WILL_CODE_INDEX_BYTES, CAP=3, BYTES=I+CAP*P,
       COUNT=4, RING=8, STRIDE=8192, MAGIC=0x34435057 };
_Static_assert(P==16384&&I==65536,"legacy 16KiB index geometry");
typedef struct {uint32_t id,base,abi,length,wear;uint8_t hash[32],layout[32];} record_t;
typedef struct {uint32_t magic,seq;record_t slot[WILL_CODE_SLOTS];uint32_t crc;} index_t;
_Static_assert(sizeof(record_t)==84&&sizeof(index_t)==5052,"same index geometry");
static uint8_t nor[BYTES],payload[COUNT][P],whole[P];
static will_code_page_t pages[COUNT];
static will_code_entry_t entries[COUNT];
static will_code_manifest_t manifest={pages,entries,COUNT,COUNT};
static uintptr_t va_slot[CAP];
static unsigned reads,writes,erases,pulls,maps,unmaps,bounds_high;
static int crc_failure; /* 1=before 4-byte CRC write, 2=after */
static bool offline;
static void reset(void){
    memset(nor,0xff,sizeof nor);memset(va_slot,0,sizeof va_slot);
    reads=writes=erases=pulls=maps=unmaps=bounds_high=0;
    crc_failure=0;offline=false;
}
static void bound(unsigned a,size_t n){
    assert(n&&a<=BYTES&&n<=BYTES-a);
    if(a+n>bounds_high)bounds_high=(unsigned)(a+n);
}
static bool rd(void*c,unsigned a,void*d,size_t n){
    (void)c;bound(a,n);++reads;memcpy(d,nor+a,n);return true;
}
static void unmapped(unsigned a,size_t n){
    if(a+n<=I)return;
    assert(a>=I);
    unsigned x=(a-I)/P,y=(unsigned)(a+n-1-I)/P;
    for(unsigned i=x;i<=y;i++)assert(i<CAP&&!va_slot[i]);
}
static bool wr(void*c,unsigned a,const void*d,size_t n){
    (void)c;bound(a,n);unmapped(a,n);++writes;
    bool fail=crc_failure&&a<I&&n==4;
    if(fail&&crc_failure==1){crc_failure=0;return false;}
    const uint8_t*q=d;
    for(size_t k=0;k<n;k++){
        assert((nor[a+k]&q[k])==q[k]);nor[a+k]&=q[k];
    }
    if(fail){crc_failure=0;return false;}return true;
}
static bool erase(void*c,unsigned a,size_t n){
    (void)c;bound(a,n);unmapped(a,n);
    assert(a%4096==0&&n%4096==0);++erases;memset(nor+a,0xff,n);return true;
}
static void content(unsigned a,const will_code_page_t*p){
    bound(a,P);assert(a>=I&&(a-I)%P==0);
    uint8_t hash[32];assert(SHA256(nor+a,P,hash)&&!memcmp(hash,p->unit.sha256,sizeof hash));
    assert(!memcmp(nor+a,payload[p->unit.id-1],p->unit.byte_size));
    for(unsigned i=p->unit.byte_size;i<P;i++)assert(nor[a+i]==0);
}
static bool map_rx(void*c,unsigned a,uintptr_t v){
    (void)c;const will_code_page_t*p=will_wcode_lookup(&manifest,v);
    assert(p&&p->unit.logical_address==v);content(a,p);
    unsigned slot=(a-I)/P;assert(!va_slot[slot]);
    for(unsigned i=0;i<CAP;i++)assert(va_slot[i]!=v);
    va_slot[slot]=v;++maps;return true;
}
static bool unmap(void*c,uintptr_t v){
    (void)c;for(unsigned i=0;i<CAP;i++)if(va_slot[i]==v){
        va_slot[i]=0;++unmaps;return true;}
    assert(false);return false;
}
static will_code_backend_t io(void){
    return(will_code_backend_t){.read=rd,.write=wr,.erase=erase,.map_rx=map_rx,.unmap=unmap,.mappings=2};
}
static void init(void){
    for(unsigned i=0;i<COUNT;i++){
        pages[i]=(will_code_page_t){.unit={.id=i+1,.provider=1,.abi=1,.version=1,
            .logical_address=WILL_CODE_BASE+i*P,.byte_size=(i%2?P-2:P-132)}};
        entries[i]=(will_code_entry_t){.id=100+i,.page_id=i+1,.offset=0,.version=1};
        for(unsigned j=0;j<P;j++)payload[i][j]=(uint8_t)(23*i+13*j+1);
        memset(whole,0,P);memcpy(whole,payload[i],pages[i].unit.byte_size);
        assert(SHA256(whole,P,pages[i].unit.sha256));
        memset(pages[i].layout,(int)(55+i),sizeof pages[i].layout);
    }
    assert(will_wcode_manifest_validate(&manifest)==WILL_OK);
}
static will_status_t pull(void*c,const will_code_page_t*p,unsigned pos,void*d,unsigned n){
    (void)c;assert(p->unit.id>0&&p->unit.id<=COUNT&&n&&n<=8192&&pos+n<=p->unit.byte_size);
    ++pulls;if(offline)return WILL_ERR_OFFLINE;
    memcpy(d,payload[p->unit.id-1]+pos,n);return WILL_OK;
}
static will_code_space_t*open_region(void){
    will_code_space_t*s=will_wcode_open_index_region(&manifest,io(),CAP);assert(s);return s;
}
static will_status_t acquire(will_code_space_t*s,unsigned i){
    return will_wcode_acquire_page(s,pages[i].unit.logical_address,pull,NULL,4096);
}
static void grab(will_code_space_t*s,unsigned i){assert(acquire(s,i)==WILL_OK);}
static void rel(will_code_space_t*s,unsigned i){
    assert(will_wcode_release_page(s,pages[i].unit.logical_address)==WILL_OK);
}
static void hit(will_code_space_t*s,unsigned i){
    unsigned old_w=writes,old_e=erases,old_p=pulls;
    offline=true;grab(s,i);offline=false;
    assert(writes==old_w&&erases==old_e&&pulls==old_p);
}
static uint32_t crc(const index_t*i){
    const uint8_t*p=(const uint8_t*)i;uint32_t c=UINT32_MAX;
    for(size_t k=0;k<offsetof(index_t,crc);k++){
        c^=p[k];for(unsigned b=0;b<8;b++)c=(c>>1)^(UINT32_C(0xedb88320)&(0u-(c&1)));
    }
    return ~c;
}
static unsigned latest(index_t*out){
    *out=(index_t){0};unsigned where=RING;
    for(unsigned i=0;i<RING;i++){
        index_t t;memcpy(&t,nor+i*STRIDE,sizeof t);
        if(t.magic==MAGIC&&t.seq%RING==i&&t.seq>out->seq&&t.crc==crc(&t)){
            *out=t;where=i;
        }
    }
    assert(where<RING);return where;
}
static uint32_t live_index(unsigned expected){
    index_t t;latest(&t);unsigned used=0;uint32_t mask=0;
    for(unsigned i=0;i<WILL_CODE_SLOTS;i++)if(t.slot[i].id){
        assert(i<CAP);const record_t*r=t.slot+i;assert(r->id<=COUNT);
        const will_code_page_t*p=pages+r->id-1;
        assert(r->base==p->unit.logical_address&&r->abi==p->unit.abi&&r->length==p->unit.byte_size);
        assert(!memcmp(r->hash,p->unit.sha256,32)&&!memcmp(r->layout,p->layout,32));
        assert(!(mask&(UINT32_C(1)<<(r->id-1))));mask|=UINT32_C(1)<<(r->id-1);
        content(I+i*P,p);++used;
    }
    assert(used==expected&&used<CAP);return mask;
}
static void basics(void){
    reset();
    assert(!will_wcode_open_index_region(&manifest,io(),0));
    assert(!will_wcode_open_index_region(&manifest,io(),1));
    assert(!will_wcode_open_index_region(&manifest,io(),WILL_CODE_SLOTS+1));
    assert(!reads&&!writes&&!erases);
    will_code_space_t*s=open_region();grab(s,0);grab(s,1);
    assert(live_index(2)==3&&will_wcode_evict_page(s,1)==WILL_ERR_BUSY);
    unsigned w=writes,e=erases,p=pulls;
    will_status_t rc=acquire(s,2);
    assert((rc==WILL_ERR_BUSY||rc==WILL_ERR_NO_SPACE)&&writes==w&&erases==e&&pulls==p);
    assert(will_wcode_close(s)==WILL_ERR_BUSY);
    /* With one page unpinned, a new page installs into the third physical
       shadow slot before updating the centralized index or losing old data. */
    rel(s,1);grab(s,2);assert(live_index(2)==5);
    rel(s,0);rel(s,2);assert(will_wcode_close(s)==WILL_OK);
    s=open_region();hit(s,0);rel(s,0);hit(s,2);rel(s,2);
    assert(will_wcode_stats(s).recovered==2);
    assert(will_wcode_evict_page(s,3)==WILL_OK&&live_index(1)==1);
    assert(will_wcode_close(s)==WILL_OK);
    s=open_region();hit(s,0);rel(s,0);grab(s,3);rel(s,3);
    assert(live_index(2)==9&&will_wcode_close(s)==WILL_OK);
    assert(bounds_high==BYTES);
}
static void interrupted_index(void){
    for(int cut=1;cut<=2;cut++){
        reset();will_code_space_t*s=open_region();grab(s,0);grab(s,1);rel(s,1);
        uint8_t durable[2*P];memcpy(durable,nor+I,sizeof durable);
        crc_failure=cut;assert(acquire(s,2)!=WILL_OK);
        /* Shadow copy failure must not erase either old physical page. */
        assert(!memcmp(durable,nor+I,sizeof durable));
        unsigned w=writes,p=pulls,e=erases;
        assert(acquire(s,3)!=WILL_OK&&writes==w&&pulls==p&&erases==e);
        rel(s,0);assert(will_wcode_close(s)==WILL_OK);
        s=open_region();hit(s,0);rel(s,0);
        unsigned live=cut==1?1:2;hit(s,live);rel(s,live);
        assert(live_index(2)==(cut==1?3u:5u));
        assert(will_wcode_close(s)==WILL_OK&&bounds_high==BYTES);
    }
}
static void invalid_extent(void){
    reset();will_code_space_t*s=open_region();grab(s,0);rel(s,0);
    assert(will_wcode_close(s)==WILL_OK);
    index_t idx;unsigned i=latest(&idx);
    unsigned slot=0;while(slot<CAP&&!idx.slot[slot].id)slot++;
    assert(slot<CAP);
    /* CRC-valid index from a larger physical region. No record outside the
       explicitly supplied 3-page data extent may be authorized or read. */
    idx.slot[CAP]=idx.slot[slot];memset(&idx.slot[slot],0,sizeof idx.slot[slot]);
    idx.crc=crc(&idx);memcpy(nor+i*STRIDE,&idx,sizeof idx);
    unsigned w=writes,e=erases,m=maps,prev=reads;
    assert(!will_wcode_open_index_region(&manifest,io(),CAP));
    assert(writes==w&&erases==e&&maps==m&&reads-prev==RING);
}
static void no_shadow(void){
    reset();index_t idx={.magic=MAGIC,.seq=1};
    for(unsigned i=0;i<CAP;i++){
        const will_code_page_t*p=pages+i;
        record_t*r=idx.slot+i;r->id=p->unit.id;r->base=(uint32_t)p->unit.logical_address;
        r->abi=p->unit.abi;r->length=p->unit.byte_size;
        memcpy(r->hash,p->unit.sha256,32);memcpy(r->layout,p->layout,32);
        memset(nor+I+i*P,0,P);memcpy(nor+I+i*P,payload[i],p->unit.byte_size);
        content(I+i*P,p);
    }
    idx.crc=crc(&idx);memcpy(nor+STRIDE,&idx,sizeof idx);
    unsigned w=writes,e=erases,m=maps,prev=reads;
    assert(!will_wcode_open_index_region(&manifest,io(),CAP));
    assert(writes==w&&erases==e&&maps==m&&reads-prev==RING);
}
int main(void){
    init();basics();interrupted_index();invalid_extent();no_shadow();
    puts("3-slot index region PASS: 2 pins + shadow, full physical content, persistence, failed index commit, explicit eviction, exact extent bounds, CRC-valid foreign slot rejected");
    return 0;
}
