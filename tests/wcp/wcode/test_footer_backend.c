#include "willos/wcode/footer.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
enum { PAGE=WILL_FOOTER_PAGE, COUNT=4, SECTOR=4096 };
_Static_assert((unsigned)WILL_CODE_SIZE==PAGE,"Footer geometry");
typedef struct {
    uint8_t raw[COUNT*PAGE];
    unsigned slots,reads,writes,erases,sectors,pulls,maps,unmaps,fail_write,cut;
    bool fail_map,fail_unmap,fail_erase,fail_pull,wrong_pull;
    uintptr_t owners[COUNT];
} fixture_t;
static fixture_t f;
static uint8_t payload[COUNT][PAGE],scratch[PAGE];
static will_code_page_t pages[COUNT];
static will_code_entry_t entries[COUNT];
static will_code_manifest_t manifest={pages,entries,COUNT,COUNT};
static void reset(unsigned slots){
    assert(slots&&slots<=COUNT);memset(&f,0,sizeof f);
    memset(f.raw,0xff,sizeof f.raw);f.slots=slots;
}
static bool bounds(const fixture_t*q,unsigned a,size_t n){
    size_t size=q->slots*PAGE;return a<=size&&n<=size-a;
}
static bool rd(void*ctx,unsigned a,void*dst,size_t n){
    fixture_t*q=ctx;assert(bounds(q,a,n));++q->reads;
    memcpy(dst,q->raw+a,n);return true;
}
static void not_mapped(const fixture_t*q,unsigned a,size_t n){
    assert(n&&bounds(q,a,n));
    for(unsigned i=a/PAGE;i<=(a+n-1)/PAGE;i++)assert(!q->owners[i]);
}
static bool wr(void*ctx,unsigned a,const void*src,size_t n){
    fixture_t*q=ctx;const uint8_t*b=src;not_mapped(q,a,n);
    bool fail=++q->writes==q->fail_write;
    if(fail&&q->cut<n)n=q->cut;
    for(size_t i=0;i<n;i++){
        assert((q->raw[a+i]&b[i])==b[i]);q->raw[a+i]&=b[i];
    }
    return !fail;
}
static bool erase(void*ctx,unsigned a,size_t n){
    fixture_t*q=ctx;not_mapped(q,a,n);assert(a%SECTOR==0&&n%SECTOR==0);
    ++q->erases;q->sectors+=(unsigned)n/SECTOR;
    /* No still-committed physical slot may be erased. */
    for(unsigned i=a/PAGE;i<=(a+n-1)/PAGE;i++)
        assert(memcmp(q->raw+(i+1)*PAGE-4,"CMIT",4)!=0);
    if(q->fail_erase)return false;
    memset(q->raw+a,0xff,n);return true;
}
static bool map_rx(void*ctx,unsigned a,uintptr_t va){
    fixture_t*q=ctx;assert(a%PAGE==0&&bounds(q,a,PAGE)&&!q->owners[a/PAGE]);
    const will_code_page_t*p=will_wcode_lookup(&manifest,va);
    assert(p&&va==p->unit.logical_address);
    will_code_backend_t b={.ctx=q,.read=rd};
    assert(will_wcode_footer_verify(&b,a,p,scratch)==WILL_OK);
    ++q->maps;if(q->fail_map)return false;
    for(unsigned i=0;i<q->slots;i++)assert(q->owners[i]!=va);
    q->owners[a/PAGE]=va;return true;
}
static bool unmap(void*ctx,uintptr_t va){
    fixture_t*q=ctx;++q->unmaps;if(q->fail_unmap)return false;
    for(unsigned i=0;i<q->slots;i++)if(q->owners[i]==va){q->owners[i]=0;return true;}
    assert(false);return false;
}
static will_code_backend_t backend(unsigned mappings){
    return(will_code_backend_t){.ctx=&f,.read=rd,.write=wr,.erase=erase,
        .map_rx=map_rx,.unmap=unmap,.mappings=mappings};
}
static void digest(unsigned i,unsigned length){
    assert(i<COUNT&&length<=PAGE);pages[i].unit.byte_size=length;
    memset(scratch,0,sizeof scratch);memcpy(scratch,payload[i],length);
    assert(SHA256(scratch,sizeof scratch,pages[i].unit.sha256));
}
static void init_manifest(void){
    for(unsigned i=0;i<COUNT;i++){
        pages[i]=(will_code_page_t){.unit={.id=i+1,.provider=1,.abi=1,
            .version=1,.logical_address=WILL_CODE_BASE+i*PAGE}};
        entries[i]=(will_code_entry_t){.id=100+i,.page_id=i+1,.offset=0,.version=1};
        memset(pages[i].layout,(int)(0x41+i),sizeof pages[i].layout);
        for(unsigned j=0;j<PAGE;j++)payload[i][j]=(uint8_t)(13*j+17*i+1);
        digest(i,i==0?WILL_FOOTER_LIMIT:1200+i*7);
    }
    assert(will_wcode_manifest_validate(&manifest)==WILL_OK);
}
static will_status_t pull(void*ctx,const will_code_page_t*p,unsigned pos,void*dst,unsigned n){
    fixture_t*q=ctx;assert(p->unit.id&&p->unit.id<=COUNT&&n&&n<=8192);
    assert(pos<=p->unit.byte_size&&n<=p->unit.byte_size-pos);++q->pulls;
    if(q->fail_pull)return WILL_ERR_OFFLINE;
    memcpy(dst,payload[p->unit.id-1]+pos,n);
    if(q->wrong_pull)((uint8_t*)dst)[0]^=1;
    return WILL_OK;
}
static will_status_t acquire(will_code_space_t*s,unsigned i){
    return will_wcode_acquire_page(s,pages[i].unit.logical_address,pull,&f,4096);
}
static void release(will_code_space_t*s,unsigned i){
    assert(will_wcode_release_page(s,pages[i].unit.logical_address)==WILL_OK);
}
static will_code_space_t*open_footer(unsigned slots,unsigned maps){
    will_code_space_t*s=will_wcode_open_footer(&manifest,backend(maps),slots);assert(s);return s;
}
static void offline_hit(will_code_space_t*s,unsigned i){
    unsigned w=f.writes,p=f.pulls,e=f.erases;f.fail_pull=true;
    assert(acquire(s,i)==WILL_OK&&f.writes==w&&f.pulls==p&&f.erases==e);
    f.fail_pull=false;
}
static void basic(void){
    reset(2);will_code_space_t*s=open_footer(2,1);
    assert(acquire(s,0)==WILL_OK&&f.pulls>=4&&f.writes&&!f.erases);
    assert(will_wcode_footer_verify(&(will_code_backend_t){.ctx=&f,.read=rd},0,pages,scratch)==WILL_OK);
    unsigned w=f.writes,p=f.pulls;
    assert(acquire(s,0)==WILL_OK&&f.writes==w&&f.pulls==p);
    assert(will_wcode_evict_page(s,pages[0].unit.id)==WILL_ERR_BUSY);
    assert(will_wcode_close(s)==WILL_ERR_BUSY);release(s,0);
    assert(will_wcode_evict_page(s,pages[0].unit.id)==WILL_ERR_BUSY);release(s,0);
    assert(acquire(s,1)==WILL_OK);release(s,1);assert(f.unmaps>=1&&!f.erases);
    w=f.writes;
    assert(acquire(s,2)==WILL_ERR_BUSY&&f.writes==w&&!f.erases);
    assert(will_wcode_footer_verify(&(will_code_backend_t){.ctx=&f,.read=rd},0,pages,scratch)==WILL_OK);
    assert(will_wcode_close(s)==WILL_OK);
    s=open_footer(2,1);offline_hit(s,0);release(s,0);offline_hit(s,1);release(s,1);
    assert(will_wcode_evict_page(s,pages[0].unit.id)==WILL_OK&&f.erases);
    assert(acquire(s,2)==WILL_OK);release(s,2);assert(will_wcode_close(s)==WILL_OK);
    s=open_footer(2,1);offline_hit(s,1);release(s,1);offline_hit(s,2);release(s,2);
    assert(will_wcode_close(s)==WILL_OK);
}
static void torn_install(void){
    const unsigned cuts[]={0,1,2,3,4,63,123,124,4096,16256};uint8_t old[PAGE];unsigned cases=0;
    for(unsigned stage=1;stage<=3;stage++)for(unsigned k=0;k<sizeof cuts/sizeof cuts[0];k++){
        reset(2);will_code_space_t*s=open_footer(2,2);
        assert(acquire(s,0)==WILL_OK);release(s,0);memcpy(old,f.raw,PAGE);
        f.fail_write=f.writes+stage;f.cut=cuts[k];assert(acquire(s,1)!=WILL_OK);
        assert(!memcmp(old,f.raw,PAGE)&&!f.erases);assert(will_wcode_close(s)==WILL_OK);
        s=open_footer(2,2);offline_hit(s,0);release(s,0);
        unsigned w=f.writes,p=f.pulls;
        if(stage==3&&cuts[k]>=4){offline_hit(s,1);release(s,1);}
        else if(stage==1&&cuts[k]==0){
            f.fail_write=0;assert(acquire(s,1)==WILL_OK);release(s,1);
        }else{
            assert(acquire(s,1)==WILL_ERR_BUSY&&f.writes==w&&!f.erases&&f.pulls==p);
        }
        assert(!memcmp(old,f.raw,PAGE)&&will_wcode_close(s)==WILL_OK);++cases;
    }
    assert(cases==30);
}
static uint32_t footer_crc(const uint8_t*p,unsigned n){
    uint32_t c=UINT32_MAX;
    while(n--){c^=*p++;for(unsigned i=0;i<8;i++)c=(c>>1)^(UINT32_C(0xedb88320)&(0u-(c&1u)));}
    return ~c;
}
static void legacy_fixture(void){
    reset(2);will_code_space_t*s=open_footer(2,2);
    assert(acquire(s,0)==WILL_OK);release(s,0);assert(acquire(s,1)==WILL_OK);release(s,1);
    assert(will_wcode_close(s)==WILL_OK);
    /* Reconstruct the valid v2 format: remove v3 identity fields, restore
       old version byte, recompute metadata CRC, preserve commit marker. */
    uint8_t*t=f.raw+WILL_FOOTER_OFFSET;t[4]=2;t[5]=0;memset(t+84,0,28);
    uint32_t crc=footer_crc(t,120);
    for(unsigned i=0;i<4;i++)t[120+i]=(uint8_t)(crc>>(8*i));
    unsigned w=f.writes,p=f.pulls;
    s=open_footer(2,2);offline_hit(s,1);release(s,1);
    assert(acquire(s,0)==WILL_ERR_BUSY&&f.writes==w&&f.pulls==p&&!f.erases);
    assert(will_wcode_close(s)==WILL_OK);
}
static void duplicate_and_stale(void){
    reset(3);will_code_space_t*s=open_footer(3,2);
    assert(acquire(s,0)==WILL_OK);release(s,0);assert(will_wcode_close(s)==WILL_OK);
    memcpy(f.raw+PAGE,f.raw,PAGE);
    s=open_footer(3,2);offline_hit(s,0);release(s,0);
    unsigned w=f.writes;
    assert(will_wcode_evict_page(s,pages[0].unit.id)==WILL_ERR_BUSY&&f.writes==w&&!f.erases);
    assert(acquire(s,1)==WILL_OK);release(s,1);w=f.writes;
    assert(acquire(s,2)==WILL_ERR_BUSY&&f.writes==w&&!f.erases);assert(will_wcode_close(s)==WILL_OK);
    /* Corruption, unsupported version, SHA, ABI, layout, all new identity
       fields, and commit marker must never become mapped. */
    const unsigned edits[]={0,WILL_FOOTER_OFFSET+4,WILL_FOOTER_OFFSET+16,
        WILL_FOOTER_OFFSET+48,WILL_FOOTER_OFFSET+6,WILL_FOOTER_OFFSET+84,
        WILL_FOOTER_OFFSET+88,WILL_FOOTER_OFFSET+92,WILL_FOOTER_OFFSET+96,
        WILL_FOOTER_OFFSET+124};
    for(unsigned k=0;k<sizeof edits/sizeof edits[0];k++){
        reset(2);s=open_footer(2,2);
        assert(acquire(s,0)==WILL_OK);release(s,0);assert(acquire(s,1)==WILL_OK);release(s,1);
        assert(will_wcode_close(s)==WILL_OK);f.raw[edits[k]]^=1;w=f.writes;
        s=open_footer(2,2);offline_hit(s,1);release(s,1);
        assert(acquire(s,0)==WILL_ERR_BUSY&&f.writes==w&&!f.erases);
        assert(will_wcode_close(s)==WILL_OK);
    }
    /* A well-formed old record cannot match changed trusted identity.
       Preserve a valid neighboring page; no actual bytes are edited. */
    for(unsigned k=0;k<6;k++){
        reset(2);s=open_footer(2,2);assert(acquire(s,0)==WILL_OK);release(s,0);
        assert(acquire(s,1)==WILL_OK);release(s,1);assert(will_wcode_close(s)==WILL_OK);
        will_code_page_t saved=pages[0];will_code_entry_t ent=entries[0];
        switch(k){
        case 0:pages[0].layout[0]^=1;break;
        case 1:pages[0].unit.sha256[0]^=1;break;
        case 2:pages[0].unit.version++;entries[0].version++;break;
        case 3:pages[0].unit.provider=2;break;
        case 4:pages[0].unit.build_id[0]^=1;break;
        case 5:pages[0].unit.id=42;entries[0].page_id=42;break;
        }
        s=open_footer(2,2);offline_hit(s,1);release(s,1);w=f.writes;
        assert(acquire(s,0)==WILL_ERR_BUSY&&f.writes==w&&!f.erases);
        assert(will_wcode_close(s)==WILL_OK);pages[0]=saved;entries[0]=ent;
    }
}
static void failures_and_limits(void){
    reset(2);will_code_space_t*s=open_footer(2,2);
    f.wrong_pull=true;assert(acquire(s,0)!=WILL_OK&&!f.maps&&!f.writes&&!f.erases);
    f.wrong_pull=false;f.fail_pull=true;assert(acquire(s,0)!=WILL_OK&&!f.maps&&!f.writes&&!f.erases);
    assert(will_wcode_close(s)==WILL_OK);
    reset(2);s=open_footer(2,2);f.fail_map=true;
    assert(acquire(s,0)!=WILL_OK&&f.writes);assert(will_wcode_close(s)==WILL_OK);
    f.fail_map=false;s=open_footer(2,2);offline_hit(s,0);release(s,0);
    f.fail_unmap=true;unsigned w=f.writes;
    assert(will_wcode_evict_page(s,pages[0].unit.id)!=WILL_OK&&f.writes==w&&!f.erases);
    f.fail_unmap=false;f.fail_erase=true;
    assert(will_wcode_evict_page(s,pages[0].unit.id)!=WILL_OK);
    assert(will_wcode_close(s)==WILL_OK);f.fail_erase=false;s=open_footer(2,2);
    w=f.writes;f.fail_pull=true;assert(acquire(s,0)!=WILL_OK&&f.writes==w);
    f.fail_pull=false;assert(acquire(s,1)==WILL_OK);release(s,1);
    assert(will_wcode_close(s)==WILL_OK);
    /* Interrupted marker retirement: no erase until clear confirmed. */
    for(unsigned cut=0;cut<=4;cut++){
        reset(1);s=open_footer(1,1);assert(acquire(s,0)==WILL_OK);release(s,0);
        f.fail_write=f.writes+1;f.cut=cut;
        assert(will_wcode_evict_page(s,pages[0].unit.id)!=WILL_OK&&!f.erases);
        assert(will_wcode_close(s)==WILL_OK);s=open_footer(1,1);
        if(cut==0){offline_hit(s,0);release(s,0);}
        else{w=f.writes;assert(acquire(s,0)==WILL_ERR_BUSY&&f.writes==w);}
        assert(!f.erases&&will_wcode_close(s)==WILL_OK);
    }
    reset(2);digest(0,WILL_FOOTER_LIMIT+1);
    s=will_wcode_open_footer(&manifest,backend(2),2);
    if(s){assert(acquire(s,0)!=WILL_OK&&will_wcode_close(s)==WILL_OK);}
    assert(!f.writes&&!f.erases&&!f.maps);digest(0,WILL_FOOTER_LIMIT);
    assert(!will_wcode_open_footer(&manifest,backend(2),0));
    assert(!will_wcode_open_footer(&manifest,backend(2),WILL_CODE_SLOTS+1));
}
int main(void){
    init_manifest();basic();torn_install();legacy_fixture();duplicate_and_stale();failures_and_limits();
    puts("Footer backend PASS: 30 torn installs; 5 interrupted retirements; cold/hot/reopen, identities, duplicates, pinning and limits");
    return 0;
}
