#include "willos/wcode/footer.h"
#include "../../../firmware/components/will_wcode/src/loader_policy.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>

enum { P=WILL_FOOTER_PAGE, CAP=64, COUNT=4, BYTES=CAP*P };
_Static_assert((unsigned)WILL_CODE_SIZE==P&&BYTES==1048576,"Footer64 NOR geometry");
static uint8_t nor[BYTES],payload[COUNT][P],scratch[P],saved[P];
static will_code_page_t pages[COUNT];
static will_code_entry_t entries[COUNT];
static will_code_manifest_t m={.pages=pages,.entries=entries,.count=COUNT,.functions=COUNT};
static will_code_footer_manifest_t fm={.manifest=&m,.format=WILL_CODE_MANIFEST_FOOTER_V3};
static uintptr_t mapped[CAP];
static unsigned slots,reads,writes,erases,pulls,maps,unmaps;
static uint64_t read_slots,write_slots,erase_slots,full_read_slots,read_bytes;
static unsigned fail_full_slot;
static uint64_t required_blank_full_reads;
static unsigned required_blank_count;
static bool offline,legacy;
static unsigned fail_write,cut,fail_erase,fail_read_slot;
static int protected_slot=-1,new_slot=-1;
static bool replacement_committed,marker_complete;
static const uint8_t mark[4]={'C','M','I','T'};
static void reset(unsigned n){
    assert(n&&n<=CAP);slots=n;memset(nor,0xff,sizeof nor);memset(mapped,0,sizeof mapped);
    reads=writes=erases=pulls=maps=unmaps=fail_write=cut=fail_erase=0;
    read_slots=write_slots=erase_slots=full_read_slots=read_bytes=0;
    offline=legacy=false;fail_read_slot=fail_full_slot=CAP;
    required_blank_full_reads=0;required_blank_count=0;
    protected_slot=new_slot=-1;replacement_committed=marker_complete=false;
}
static uint64_t span(unsigned a,size_t n){
    assert(n&&a<=slots*P&&n<=slots*P-a);uint64_t b=0;
    for(unsigned i=a/P;i<=(a+n-1)/P;i++)b|=UINT64_C(1)<<i;
    return b;
}
static bool rd(void*c,unsigned a,void*d,size_t n){
    (void)c;uint64_t b=span(a,n);read_slots|=b;++reads;read_bytes+=n;
    if(fail_read_slot<CAP&&(b&(UINT64_C(1)<<fail_read_slot)))return false;
    if(n==P&&!(a%P)){
        if(a/P==fail_full_slot)return false;
        full_read_slots|=UINT64_C(1)<<(a/P);
    }
    memcpy(d,nor+a,n);
    if(marker_complete&&new_slot>=0&&a==(unsigned)new_slot*P&&n==P)replacement_committed=true;
    return true;
}
static void unmapped(unsigned a,size_t n){
    for(unsigned i=a/P;i<=(a+n-1)/P;i++)assert(!mapped[i]);
}
static void protect_until_commit(unsigned a,size_t n){
    if(protected_slot<0||replacement_committed)return;
    assert(!memcmp(nor+(unsigned)protected_slot*P,saved,P));
    assert(!(span(a,n)&(UINT64_C(1)<<(unsigned)protected_slot)));
}
static bool wr(void*c,unsigned a,const void*d,size_t n){
    (void)c;uint64_t b=span(a,n);unmapped(a,n);protect_until_commit(a,n);
    if(required_blank_count){
        assert((unsigned)__builtin_popcountll(full_read_slots&required_blank_full_reads)>=required_blank_count);
        required_blank_count=0;
    }
    write_slots|=b;const uint8_t*q=d;bool fail=++writes==fail_write;
    if(fail&&cut<n)n=cut;
    for(size_t k=0;k<n;k++){
        assert((nor[a+k]&q[k])==q[k]);nor[a+k]&=q[k];
    }
    if(new_slot>=0&&a==(unsigned)new_slot*P+WILL_FOOTER_COMMIT_AT&&n==4&&!fail&&
       !memcmp(nor+a,mark,4))marker_complete=true;
    return !fail;
}
static bool erase(void*c,unsigned a,size_t n){
    (void)c;uint64_t b=span(a,n);unmapped(a,n);protect_until_commit(a,n);
    assert(!(a%4096||n%4096));erase_slots|=b;++erases;
    if(!legacy){
        for(unsigned i=a/P;i<=(a+n-1)/P;i++)assert(memcmp(nor+(i+1)*P-4,mark,4));
    }
    if(erases==fail_erase){ /* Simulate a torn NOR sector erase. */
        size_t k=cut<n?cut:n;memset(nor+a,0xff,k);return false;
    }
    memset(nor+a,0xff,n);return true;
}
static void content(unsigned a,const will_code_page_t*p){
    (void)span(a,P);assert(!(a%P));
    assert(p->unit.byte_size<=WILL_FOOTER_LIMIT&&!memcmp(nor+a,payload[p->unit.id-1],p->unit.byte_size));
    for(unsigned i=p->unit.byte_size;i<WILL_FOOTER_OFFSET;i++)assert(nor[a+i]==0);
    assert(will_wcode_page_matches_digest(p,nor+a,p->unit.byte_size));
    assert(!memcmp(nor+a+WILL_FOOTER_COMMIT_AT,mark,4));
}
static bool map_rx(void*c,unsigned a,uintptr_t v){
    (void)c;const will_code_page_t*p=will_wcode_lookup(&m,v);
    assert(p&&v==p->unit.logical_address&&!(a%P)&&a<slots*P&&!mapped[a/P]);
    content(a,p);
    for(unsigned i=0;i<slots;i++)assert(mapped[i]!=v);
    mapped[a/P]=v;++maps;return true;
}
static bool unmap(void*c,uintptr_t v){
    (void)c;for(unsigned i=0;i<slots;i++)if(mapped[i]==v){mapped[i]=0;++unmaps;return true;}
    assert(false);return false;
}
static will_code_backend_t io(void){
    return(will_code_backend_t){.read=rd,.write=wr,.erase=erase,.map_rx=map_rx,.unmap=unmap,.mappings=2};
}
static void bind(void){
    assert(will_wcode_manifest_footer_digest(&m,fm.sha256));
}
static void init(void){
    for(unsigned i=0;i<COUNT;i++){
        pages[i]=(will_code_page_t){.unit={.id=i+1,.provider=1,.abi=1,.version=1,
            .logical_address=WILL_CODE_BASE+i*P,.byte_size=(i%2?1200+i:WILL_FOOTER_LIMIT)}};
        entries[i]=(will_code_entry_t){.id=100+i,.page_id=i+1,.offset=0,.version=1};
        memset(pages[i].unit.build_id,0x77,sizeof pages[i].unit.build_id);
        memset(pages[i].layout,(int)(0x44+i),sizeof pages[i].layout);
        for(unsigned j=0;j<P;j++)payload[i][j]=(uint8_t)(23*i+13*j+1);
        memset(scratch,0,P);memcpy(scratch,payload[i],pages[i].unit.byte_size);
        assert(SHA256(scratch,P,pages[i].unit.sha256));
    }
    assert(will_wcode_manifest_validate(&m)==WILL_OK);bind();
}
static will_status_t pull(void*c,const will_code_page_t*p,unsigned pos,void*d,unsigned n){
    (void)c;assert(p->unit.id&&p->unit.id<=COUNT&&n&&n<=8192&&pos+n<=p->unit.byte_size);
    ++pulls;if(offline)return WILL_ERR_OFFLINE;
    memcpy(d,payload[p->unit.id-1]+pos,n);return WILL_OK;
}
static will_code_space_t*open_lru(void){
    unsigned w=writes,e=erases;will_status_t error=WILL_ERR_IO;
    will_code_space_t*s=will_wcode_open_footer_lru(&fm,io(),slots,&error);
    assert(s&&error==WILL_OK&&writes==w&&erases==e);return s;
}
static will_status_t acquire(will_code_space_t*s,unsigned i){
    return will_wcode_acquire_page(s,pages[i].unit.logical_address,pull,NULL,4096);
}
static void grab(will_code_space_t*s,unsigned i){assert(acquire(s,i)==WILL_OK);}
static void rel(will_code_space_t*s,unsigned i){
    assert(will_wcode_release_page(s,pages[i].unit.logical_address)==WILL_OK);
}
static void hit(will_code_space_t*s,unsigned i){
    unsigned w=writes,p=pulls,e=erases;offline=true;grab(s,i);offline=false;
    assert(writes==w&&pulls==p&&erases==e);
}
static unsigned selected(unsigned i){
    for(unsigned k=0;k<slots;k++)if(mapped[k]==pages[i].unit.logical_address)return k;
    assert(false);return CAP;
}
static void close_space(will_code_space_t*s){assert(will_wcode_close(s)==WILL_OK);}
static bool blank(unsigned slot){
    for(unsigned i=0;i<P;i++)if(nor[slot*P+i]!=0xff)return false;
    return true;
}
static void watch(unsigned old,unsigned next){
    protected_slot=(int)old;new_slot=(int)next;
    replacement_committed=marker_complete=false;memcpy(saved,nor+old*P,P);
}
static void stop_watch(void){protected_slot=new_slot=-1;}
static void normal_lru(void){
    reset(3);will_code_space_t*s=open_lru();
    grab(s,0);unsigned a=selected(0);grab(s,1);unsigned b=selected(1);
    assert(a!=b&&erases==0);unsigned w=writes,p=pulls,e=erases;
    assert(acquire(s,2)==WILL_ERR_BUSY&&writes==w&&pulls==p&&erases==e);
    assert(will_wcode_close(s)==WILL_ERR_BUSY);
    rel(s,0);unsigned spare=3-a-b;assert(blank(spare));watch(a,spare);
    grab(s,2);assert(replacement_committed&&selected(2)==spare&&selected(1)==b);
    assert(blank(a));stop_watch();rel(s,1);rel(s,2);close_space(s);
    s=open_lru();hit(s,1);rel(s,1);hit(s,2);rel(s,2);
    /* Hot access updates LRU: page 1 used again, so page 2 becomes oldest. */
    hit(s,1);rel(s,1);watch(spare,a);
    grab(s,3);assert(replacement_committed&&selected(3)==a&&blank(spare));
    stop_watch();rel(s,3);close_space(s);
    s=open_lru();hit(s,1);rel(s,1);hit(s,3);rel(s,3);close_space(s);
}
static void interrupted_install(void){
    const unsigned cuts[]={0,1,2,3,4,63,123,124,4096,16256};
    for(unsigned stage=1;stage<=3;stage++)for(unsigned k=0;k<sizeof cuts/sizeof cuts[0];k++){
        reset(3);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);
        grab(s,1);unsigned b=selected(1);rel(s,0);unsigned spare=3-a-b;watch(a,spare);
        uint8_t other[P];memcpy(other,nor+b*P,P);
        fail_write=writes+stage;cut=cuts[k];
        assert(acquire(s,2)!=WILL_OK);
        assert(!replacement_committed&&!memcmp(saved,nor+a*P,P)&&!memcmp(other,nor+b*P,P)&&!erases);
        stop_watch();rel(s,1);close_space(s);s=open_lru();
        hit(s,0);rel(s,0);hit(s,1);rel(s,1);
        if(stage==3&&cuts[k]>=4){hit(s,2);rel(s,2);}
        if(!(stage==1&&cuts[k]==0)){
            unsigned w=writes,e=erases,p=pulls;
            assert(acquire(s,3)==WILL_ERR_BUSY&&writes==w&&erases==e&&pulls==p);
        }
        close_space(s);
    }
}
static void interrupted_retirement(void){
    /* Explicit retirement after removing the mapping: failed marker write
       cannot erase; zero marker may be reclaimed only under trusted identity. */
    for(unsigned k=0;k<=4;k++){
        reset(3);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);rel(s,0);
        fail_write=writes+1;cut=k;
        assert(will_wcode_evict_page(s,1)!=WILL_OK&&!erases);close_space(s);
        s=open_lru();
        if(k==0){hit(s,0);rel(s,0);}
        else{unsigned w=writes;offline=true;assert(acquire(s,0)!=WILL_OK&&writes==w);offline=false;}
        /* k=4 has complete revocation, k=1..3 is uncertain quarantine. */
        if(k<4)assert(!blank(a));
        close_space(s);
    }
    reset(3);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);rel(s,0);
    fail_erase=erases+1;cut=4096;
    assert(will_wcode_evict_page(s,1)!=WILL_OK);close_space(s);
    s=open_lru();unsigned w=writes,e=erases;offline=true;
    assert(acquire(s,0)!=WILL_OK&&writes==w&&erases==e);offline=false;
    assert(!blank(a));grab(s,1);rel(s,1);assert(!(erase_slots&~(UINT64_C(1)<<a)));close_space(s);
}
static void replacement_retirement_interruption(void){
    for(unsigned mode=0;mode<3;mode++){
        reset(3);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);
        grab(s,1);unsigned b=selected(1);rel(s,0);unsigned spare=3-a-b;watch(a,spare);
        uint8_t other[P];memcpy(other,nor+b*P,P);
        if(mode==0||mode==1){fail_write=writes+4;cut=mode==0?0:4;}
        else{fail_erase=erases+1;cut=4096;}
        will_status_t r=acquire(s,2);
        if(r==WILL_OK)rel(s,2);
        assert(replacement_committed&&!memcmp(other,nor+b*P,P));
        if(mode<2)assert(!erases); /* failed retirement write must not erase */
        stop_watch();rel(s,1);close_space(s);s=open_lru();
        hit(s,1);rel(s,1);hit(s,2);rel(s,2);
        if(mode==0){hit(s,0);rel(s,0);} /* marker still valid after zero-byte failure */
        close_space(s);
    }
}
static void recover_high_slot(void){
    reset(64);will_code_space_t*s=open_lru();assert(read_slots==UINT64_MAX);
    grab(s,0);unsigned a=selected(0);rel(s,0);close_space(s);
    /* A real saved Footer installed through production API is placed in
       highest physical slot. Existing lower slots are replaced by blank. */
    assert(a<63);memcpy(nor+63*P,nor+a*P,P);memset(nor+a*P,0xff,P);
    read_slots=0;s=open_lru();assert(read_slots==UINT64_MAX);
    hit(s,0);assert(selected(0)==63&&will_wcode_evict_page(s,1)==WILL_ERR_BUSY);
    rel(s,0);assert(will_wcode_evict_page(s,1)==WILL_OK&&blank(63));
    assert(erase_slots==(UINT64_C(1)<<63));close_space(s);
    reset(64);s=open_lru();grab(s,0);a=selected(0);rel(s,0);close_space(s);
    memcpy(scratch,nor+a*P,P);memset(nor,0x84,63*P);memcpy(nor+63*P,scratch,P);
    fail_read_slot=63;will_status_t err=WILL_OK;unsigned w=writes,e=erases;
    assert(!will_wcode_open_footer_lru(&fm,io(),slots,&err)&&err==WILL_ERR_IO);
    assert(writes==w&&erases==e);fail_read_slot=CAP;
    s=open_lru();hit(s,0);assert(selected(0)==63);
    unsigned pp=pulls;assert(acquire(s,1)==WILL_ERR_BUSY&&writes==w&&erases==e&&pulls==pp);
    rel(s,0);close_space(s);
}
static void duplicates_retired_foreign(void){
    reset(4);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);
    grab(s,1);unsigned b=selected(1);rel(s,0);rel(s,1);close_space(s);
    assert(a<2&&b<2);memcpy(scratch,nor+a*P,P);
    /* Place canonical A at slot0, complete duplicate slot1, trusted
       marker-zero B slot2, foreign/partial slot3. */
    uint8_t old_b[P];memcpy(old_b,nor+b*P,P);memcpy(nor,scratch,P);memcpy(nor+P,scratch,P);
    memcpy(nor+2*P,old_b,P);memset(nor+2*P+WILL_FOOTER_COMMIT_AT,0,4);
    memset(nor+3*P,0x7b,P);
    memcpy(saved,nor+3*P,P);s=open_lru();hit(s,0);assert(selected(0)==0);
    /* Reclaim known duplicate/retired only, though there are no blank slots
       initially. Pinned canonical and unrelated foreign must survive. */
    grab(s,2);assert(!(erase_slots&((UINT64_C(1)<<0)|(UINT64_C(1)<<3))));
    assert(erase_slots&((UINT64_C(1)<<1)|(UINT64_C(1)<<2)));
    assert(!memcmp(saved,nor+3*P,P));rel(s,0);rel(s,2);close_space(s);
    s=open_lru();hit(s,0);rel(s,0);hit(s,2);rel(s,2);close_space(s);
}
static void identity_and_legacy(void){
    reset(4);will_status_t e=WILL_OK;will_code_footer_manifest_t bad=fm;
    bad.sha256[0]^=1;assert(!will_wcode_open_footer_lru(&bad,io(),slots,&e)&&e==WILL_ERR_INVALID);
    bad=fm;bad.format=0;e=WILL_OK;assert(!will_wcode_open_footer_lru(&bad,io(),slots,&e)&&e==WILL_ERR_INVALID);
    assert(!writes&&!erases&&!maps);
    will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);rel(s,0);close_space(s);
    will_code_page_t prior_pages[COUNT];will_code_entry_t prior_entries[COUNT];
    memcpy(prior_pages,pages,sizeof pages);memcpy(prior_entries,entries,sizeof entries);
    will_code_manifest_t prior={.pages=prior_pages,.entries=prior_entries,.count=COUNT,.functions=COUNT};
    will_code_footer_manifest_t pf={.manifest=&prior,.format=WILL_CODE_MANIFEST_FOOTER_V3};
    assert(will_wcode_manifest_footer_digest(&prior,pf.sha256)&&!memcmp(fm.sha256,pf.sha256,32));
    memcpy(saved,nor+a*P,P);pages[0].unit.version++;entries[0].version++;
    for(unsigned i=0;i<COUNT;i++)memset(pages[i].unit.build_id,0x79,sizeof pages[i].unit.build_id);
    bind();s=open_lru();unsigned w=writes,ee=erases;offline=true;
    assert(acquire(s,0)!=WILL_OK&&writes==w&&erases==ee);offline=false;
    assert(will_wcode_footer_reclaim_old(s,&pf,a)==WILL_ERR_BUSY&&writes==w&&erases==ee);
    assert(!memcmp(saved,nor+a*P,P));grab(s,0);unsigned fresh=selected(0);assert(fresh!=a);
    assert(!memcmp(saved,nor+a*P,P));
    bad=pf;bad.sha256[0]^=1;w=writes;ee=erases;
    assert(will_wcode_footer_reclaim_old(s,&bad,a)==WILL_ERR_INVALID&&writes==w&&erases==ee);
    assert(will_wcode_footer_reclaim_old(s,&pf,fresh)==WILL_ERR_BUSY&&writes==w&&erases==ee);
    assert(will_wcode_footer_reclaim_old(s,&pf,a)==WILL_OK&&blank(a));
    assert(mapped[fresh]==pages[0].unit.logical_address);rel(s,0);close_space(s);
    s=open_lru();hit(s,0);rel(s,0);close_space(s);
    memcpy(pages,prior_pages,sizeof pages);memcpy(entries,prior_entries,sizeof entries);bind();
    /* Real old centralized index image, not a fabricated header; it has
       valid magic/seq/CRC and occupied physical data. */
    reset(64);legacy=true;will_code_backend_t b=io();b.mappings=0;b.map_rx=NULL;b.unmap=NULL;
    s=will_wcode_open_index_region(&m,b,3);assert(s);
    grab(s,0);rel(s,0);close_space(s);legacy=false;
    w=writes;ee=erases;e=WILL_OK;
    assert(!will_wcode_open_footer_lru(&fm,io(),slots,&e)&&e==WILL_ERR_STALE);
    assert(writes==w&&erases==ee&&!maps);
}
static will_code_space_t*open_lazy(void){
    unsigned w=writes,e=erases;will_status_t err=WILL_ERR_IO;
    will_code_space_t*s=will_wcode_open_footer_lru_lazy(&fm,io(),slots,&err);
    assert(s&&err==WILL_OK&&writes==w&&erases==e);return s;
}
static void reset_read_accounting(void){reads=0;read_slots=full_read_slots=read_bytes=0;}
static void lazy_scan_bound(void){
    reset(64);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);
    rel(s,0);close_space(s);uint64_t valid_bit=UINT64_C(1)<<a;
    reset_read_accounting();s=open_lazy();
    will_code_stats_t st=will_wcode_stats(s);
    assert(read_slots==UINT64_MAX&&full_read_slots==valid_bit);
    assert(st.recovered==1&&st.footer_pending_slots==63&&st.footer_quarantined==0);
    assert(read_bytes<=40*1024);
    uint64_t boot_bytes=read_bytes;hit(s,0);rel(s,0);
    assert(will_wcode_stats(s).footer_pending_slots==63);
    required_blank_full_reads=~valid_bit;required_blank_count=2;
    grab(s,1);assert(!required_blank_count);rel(s,1);
    assert(will_wcode_stats(s).footer_pending_slots<=61);
    printf("Footer lazy startup: %llu bytes, 1 committed + 63 blank candidates, full verified spares before program\n",
           (unsigned long long)boot_bytes);
    close_space(s);
}
static void lazy_torn_and_io(void){
    reset(3);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);rel(s,0);close_space(s);
    assert(a==0);
    /* Programmed prefix but untouched FF metadata: unsafe to assume blank. */
    memset(nor+P,0x6a,32);memcpy(saved,nor+P,P);
    reset_read_accounting();s=open_lazy();
    assert(will_wcode_stats(s).footer_pending_slots==2&&full_read_slots==1);
    hit(s,0);unsigned w=writes,p=pulls,e=erases;
    assert(acquire(s,1)==WILL_ERR_BUSY&&writes==w&&pulls==p&&erases==e);
    assert(will_wcode_stats(s).footer_pending_slots==0&&will_wcode_stats(s).footer_quarantined==1);
    assert(!memcmp(saved,nor+P,P)&&!(erase_slots&(UINT64_C(1)<<1)));
    rel(s,0);grab(s,1);assert(selected(1)==2&&blank(0)&&!memcmp(saved,nor+P,P));
    rel(s,1);close_space(s);s=open_lazy();hit(s,1);rel(s,1);close_space(s);
    reset(3);s=open_lazy();assert(will_wcode_stats(s).footer_pending_slots==3);
    /* I/O failure is injected only on the first whole-slot check, not
       on initial metadata/head reads. No slot can be programmed. */
    fail_full_slot=0;w=writes;p=pulls;e=erases;
    assert(acquire(s,0)==WILL_ERR_IO&&writes==w&&pulls==p&&erases==e);
    assert(blank(0)&&blank(1)&&blank(2)&&will_wcode_stats(s).footer_pending_slots==3);
    fail_full_slot=CAP;required_blank_full_reads=7;required_blank_count=2;
    grab(s,0);assert(!required_blank_count&&will_wcode_stats(s).footer_pending_slots==1);
    rel(s,0);close_space(s);
}
static void lazy_eager_and_full(void){
    reset(4);will_code_space_t*s=open_lru();grab(s,0);unsigned a=selected(0);rel(s,0);close_space(s);
    assert(a==0);memcpy(nor+P,nor,P);memcpy(nor+2*P,nor,P);
    nor[2*P]^=1;memcpy(saved,nor+2*P,P);
    reset_read_accounting();s=open_lazy();will_code_stats_t st=will_wcode_stats(s);
    assert((full_read_slots&7)==7&&!(full_read_slots&8));
    assert(st.recovered==1&&st.footer_pending_slots==1&&st.footer_quarantined==2&&st.footer_conflict_count==1);
    hit(s,0);assert(selected(0)==0);
    grab(s,1);assert((erase_slots&2)&&!(erase_slots&5)&&!memcmp(saved,nor+2*P,P));
    rel(s,0);rel(s,1);close_space(s);
    reset(64);for(unsigned i=0;i<64;i++)nor[i*P]=0x7b;
    s=open_lazy();assert(will_wcode_stats(s).footer_pending_slots==64);
    unsigned w=writes,p=pulls,e=erases;
    assert(acquire(s,0)==WILL_ERR_BUSY&&writes==w&&pulls==p&&erases==e);
    st=will_wcode_stats(s);assert(st.footer_pending_slots==0&&st.footer_quarantined==64);
    assert(full_read_slots==UINT64_MAX);close_space(s);
}
static unsigned footer_attempt,index_attempt,whole_calls,old_pull_calls,plan_calls;
static will_status_t footer_result,index_result,whole_result;
static bool corrupt_whole;
static will_status_t policy_footer(const will_code_manifest_t *manifest,const will_wcode_loader_config_t *c){
    assert(manifest==&m&&c->footer_manifest);footer_attempt++;return footer_result;
}
static will_status_t policy_index(const will_code_manifest_t *manifest,const will_wcode_loader_config_t *c){
    assert(manifest==&m&&c);index_attempt++;return index_result;
}
static void selection_policy(void) {
    will_wcode_loader_config_t c={.footer_manifest=&fm};
    will_code_choice_t choice;
    footer_attempt=index_attempt=0;footer_result=index_result=WILL_OK;
    assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==WILL_OK&&
        footer_attempt==1&&!index_attempt&&choice==WILL_CODE_CHOICE_FOOTER);
    footer_result=WILL_ERR_NOT_FOUND;
    assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==WILL_OK&&
        footer_attempt==2&&index_attempt==1&&choice==WILL_CODE_CHOICE_MISSING);
    footer_result=WILL_ERR_STALE;index_result=WILL_ERR_IO;
    assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==WILL_ERR_IO&&
        footer_attempt==3&&index_attempt==2&&choice==WILL_CODE_CHOICE_OLD_INDEX);
    const will_status_t denied[]={WILL_ERR_INVALID,WILL_ERR_IO,WILL_ERR_BUSY,WILL_ERR_REJECTED,
        WILL_ERR_NO_SPACE,WILL_ERR_OFFLINE};
    for(unsigned i=0;i<sizeof denied/sizeof denied[0];i++){
        footer_result=denied[i];unsigned f=footer_attempt;
        assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==denied[i]&&
            footer_attempt==f+1&&index_attempt==2&&choice==WILL_CODE_CHOICE_NONE);
    }
    will_code_footer_manifest_t bad=fm;bad.sha256[0]^=1;c.footer_manifest=&bad;
    unsigned f=footer_attempt;
    assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==WILL_ERR_INVALID&&
        footer_attempt==f&&index_attempt==2);
    c.footer_manifest=NULL;index_result=WILL_OK;
    assert(will_wcode_choose_loader(&m,&c,policy_footer,policy_index,&choice)==WILL_OK&&
        footer_attempt==f&&index_attempt==3&&choice==WILL_CODE_CHOICE_LEGACY);
    c.footer_manifest=&fm;
    assert(will_wcode_choose_loader(&m,&c,NULL,policy_index,&choice)==WILL_OK&&
        footer_attempt==f&&index_attempt==4&&choice==WILL_CODE_CHOICE_LEGACY);
}
static will_status_t whole(void *ctx,const will_code_page_t *p,void *out,unsigned n){
    (void)ctx;whole_calls++;assert(n==p->unit.byte_size);
    if(whole_result!=WILL_OK)return whole_result;
    memcpy(out,payload[p->unit.id-1],n);
    if(corrupt_whole)((uint8_t *)out)[0]^=1;
    return WILL_OK;
}
static will_status_t old_pull(void *ctx,const will_code_page_t*p,unsigned off,void*out,unsigned n){
    (void)ctx;(void)p;(void)off;(void)out;(void)n;old_pull_calls++;return WILL_ERR_OFFLINE;
}
static will_code_pull_plan_t extra_plan(void *ctx,const will_code_page_t*p,bool enabled){
    (void)ctx;(void)p;(void)enabled;plan_calls++;return (will_code_pull_plan_t){0};
}
static void whole_staged(void) {
    reset(4);whole_calls=old_pull_calls=plan_calls=0;
    will_code_space_t*s=open_lazy();
    will_wcode_loader_config_t c={.whole_pull=whole,.pull=old_pull,.planner=extra_plan};
    uintptr_t va=pages[0].unit.logical_address;
    whole_result=WILL_ERR_TIMEOUT;corrupt_whole=false;
    assert(will_wcode_acquire_lazy(s,va,&c)==WILL_ERR_TIMEOUT&&!writes&&whole_calls==1);
    whole_result=WILL_OK;corrupt_whole=true;
    assert(will_wcode_acquire_lazy(s,va,&c)==WILL_ERR_REJECTED&&!writes&&whole_calls==2);
    assert(will_wcode_stats(s).footer_quarantined==0);
    corrupt_whole=false;
    assert(will_wcode_acquire_lazy(s,va,&c)==WILL_OK&&writes==3&&whole_calls==3);
    assert(!old_pull_calls&&!plan_calls&&will_wcode_stats(s).downloads==1);
    rel(s,0);close_space(s);s=open_lazy();
    assert(will_wcode_acquire_lazy(s,va,&c)==WILL_OK&&whole_calls==3);
    rel(s,0);close_space(s);
}
int main(void){
    init();selection_policy();whole_staged();lazy_scan_bound();lazy_torn_and_io();lazy_eager_and_full();normal_lru();interrupted_install();interrupted_retirement();
    replacement_retirement_interruption();recover_high_slot();duplicates_retired_foreign();identity_and_legacy();
    puts("Footer64 LRU PASS: 64-slot scan/high bit, shadow replacement/LRU/pins, 30 torn installs, retired/torn erase, trusted-only reclaim, manifest and legacy index isolation");
    return 0;
}
