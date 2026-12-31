/* Linked into an independent copy of tests/wcp/test_wcp.c only.
 * WILL_TEST_HYBRID_FIXTURE emulates fixture page0 policy using real host
 * mprotect aliases. WCP auth, RPC/txn/locks/generation paths are actual. */
static bool hybrid_increment(uint8_t *b,uint32_t n,uint32_t arg,uint32_t *out){
    if(n!=4)return false;
    *out=will_wcp_read_le(b,4)+arg;will_wcp_write_le(b,*out,4);return true;
}
static runtime_apply_report_t hybrid_apply(will_runtime_t *r,const will_apply_request_t *q,bool query){
    runtime_apply_report_t t={0};
    assert(will_runtime_apply(r,q,query,500,runtime_apply_report,&t)==WILL_WCP_OK);
    advance(520);assert(t.calls==1);return t;
}
static bool hybrid_fetch_rejection(will_wcp_t *w,const will_wcp_message_t *msg,void *ctx){
    (void)w;unsigned *count=ctx;
    assert(msg->peer==1 && msg->type==WILL_WCP_MEM_FETCH_RESULT &&
           msg->length==36 && msg->data[28]==0 && msg->data[35]!=0);
    ++*count;return true;
}
static void test_hybrid_fixture(void){
    master=1;size=2;wide=true;
    const will_apply_entry_t method={1,1,hybrid_increment};
    will_wdsm_memory_t *m[3]={0};
    for(unsigned i=1;i<=2;i++){
        will_runtime_config_t c={.network=node_config(i,1,false),.master=1,.roster=3,
            .base=0x10000000,.page_size=4096,.peer_pages=true,.methods=&method,.method_count=1};
        nodes[i].runtime=will_runtime_open(&c);assert(nodes[i].runtime);
        nodes[i].wcp=will_runtime_transport(nodes[i].runtime);
        m[i]=will_runtime_memory(nodes[i].runtime);
        assert(will_mem_enable_peer_guarded(m[i]));
    }
    advance(2000);
    will_mem_ref_t protected_ref,ordinary;
    wdsm_result_t a={0},b={0};
    assert(will_mem_alloc(m[1],4096,&protected_ref,1500,wdsm_done,&a)==WILL_OK);
    advance(450);assert(a.calls==1&&a.status==WILL_OK&&a.page==0);
    assert(will_mem_alloc(m[2],4096,&ordinary,1500,wdsm_done,&b)==WILL_OK);
    advance(450);assert(b.calls==1&&b.status==WILL_OK&&b.page!=0);
    uint32_t *x=will_mem_peer_guarded_pointer(m[1],protected_ref);
    uint32_t *y=will_mem_peer_guarded_pointer(m[2],protected_ref);
    assert(x&&y&&x!=y&&!will_mem_peer_guarded_pointer(m[1],ordinary)&&!will_mem_peer_guarded_pointer(m[2],ordinary));
    guard_denied(x);guard_denied(y);
    a=(wdsm_result_t){0};
    assert(will_vmem_resolve(m[1],protected_ref,(uintptr_t)x,500,wdsm_done,&a)==WILL_OK&&a.calls==1&&a.status==WILL_OK);
    for(unsigned j=0;j<1024;j++)x[j]=j;
    uint8_t original[4096],out[4096];
    for(unsigned j=0;j<4096;j++)original[j]=(uint8_t)(j*23+5);
    assert(will_mem_write(m[2],ordinary,0,original,sizeof original)==WILL_OK);
    for(unsigned n=4;n<=4096;n*=1024){
      address_result_t report={0};
      assert(will_mem_fetch(m[1],ordinary,0,out,n,500,memory_done,&report)==WILL_OK);
      advance(520);assert(report.calls==1&&report.status==WILL_OK&&!memcmp(out,original,n));
    }
    address_result_t rd={0};out[0]=0x6a;
    assert(will_mem_read(m[1],protected_ref,0,out,4)==WILL_ERR_UNSUPPORTED);
    assert(will_mem_write(m[1],protected_ref,0,out,4)==WILL_ERR_UNSUPPORTED);
    assert(will_mem_fetch(m[2],protected_ref,0,out,4,500,memory_done,&rd)==WILL_ERR_UNSUPPORTED&&!rd.calls);
    assert(will_mem_peer_lock(m[1],protected_ref,true)==WILL_ERR_UNSUPPORTED);
    assert(will_mem_free(m[1],protected_ref,500,wdsm_done,&a)==WILL_ERR_UNSUPPORTED);
    /* Direct remote APPLY path reaches owner provider: trusted transport alone
       is not authority to touch the guarded application slot. */
    will_page_entry_t e;assert(will_gaddr_query(will_runtime_addresses(nodes[2].runtime),0,&e)==WILL_OK);
    will_apply_request_t p={.ref=protected_ref,.owner=1,.owner_epoch=1,.request=1,.ownership=e.ownership,.offset=0,.length=4,.function=1,.version=1,.argument=13};
    runtime_apply_report_t rr=hybrid_apply(nodes[2].runtime,&p,false);
    assert(rr.result==WILL_WCP_RPC_OK&&rr.status!=0&&x[0]==0&&x[1023]==1023);
    assert(will_gaddr_query(will_runtime_addresses(nodes[1].runtime),b.page,&e)==WILL_OK);
    will_apply_request_t q={.ref=ordinary,.owner=2,.owner_epoch=1,.request=1,.ownership=e.ownership,.offset=0,.length=4,.function=1,.version=1,.argument=7};
    uint32_t expect=will_wcp_read_le(original,4)+7;
    for(unsigned j=0;j<3;j++){
       rr=hybrid_apply(nodes[1].runtime,&q,j==2);
       assert(rr.result==WILL_WCP_RPC_OK&&rr.status==0&&rr.value==expect);
    }
    assert(will_mem_read(m[2],ordinary,0,out,sizeof out)==WILL_OK&&will_wcp_read_le(out,4)==expect&&!memcmp(out+4,original+4,4092));
    q.request++;q.ref.generation++;
    rr=hybrid_apply(nodes[1].runtime,&q,false);assert(rr.result==WILL_WCP_RPC_OK&&rr.status!=0);
    q.ref.generation--;q.request++;q.ownership++;
    rr=hybrid_apply(nodes[1].runtime,&q,false);assert(rr.result==WILL_WCP_RPC_OK&&rr.status!=0);
    q.ownership--;q.request++;q.owner_epoch++;
    assert(will_runtime_apply(nodes[1].runtime,&q,false,180,runtime_apply_report,&rr)!=WILL_WCP_OK);
    q.owner_epoch--;q.request++;
    assert(will_mem_peer_lock(m[2],ordinary,true)==WILL_OK);
    rr=hybrid_apply(nodes[1].runtime,&q,false);assert(rr.result==WILL_WCP_RPC_OK&&rr.status!=0);
    rd=(address_result_t){0};
    will_status_t s=will_mem_fetch(m[1],ordinary,0,out,4,200,memory_done,&rd);
    if(s==WILL_OK){advance(220);assert(rd.calls&&rd.status!=WILL_OK);}
    assert(will_mem_peer_lock(m[2],ordinary,false)==WILL_OK);
    assert(will_mem_read(m[2],ordinary,0,out,4)==WILL_OK&&will_wcp_read_le(out,4)==expect);
    /* Exercise remote provider protection independently of the public requester
       guard, using only the authenticated private test transport. */
    unsigned rejected=0;
    assert(will_wcp_register(nodes[2].wcp,WILL_WCP_MEM_FETCH_RESULT,NULL,NULL));
    assert(will_wcp_register(nodes[2].wcp,WILL_WCP_MEM_FETCH_RESULT,hybrid_fetch_rejection,&rejected));
    assert(will_gaddr_query(will_runtime_addresses(nodes[2].runtime),0,&e)==WILL_OK);
    uint8_t body[35]={0};
    will_wcp_write_le(body,e.master_epoch,8);will_wcp_write_le(body+8,e.view,4);
    will_wcp_write_le(body+12,1,8);will_wcp_write_le(body+20,protected_ref.generation,4);
    will_wcp_write_le(body+24,e.ownership,4);will_wcp_write_le(body+33,4,2);
    will_wcp_options_t opt={WILL_WCP_P0,true,0x771};
    assert(will_wcp_send(nodes[2].wcp,1,WILL_WCP_MEM_FETCH,body,sizeof body,&opt,NULL,NULL,NULL)==WILL_WCP_OK);
    advance(500);assert(rejected==1);
    uint8_t batch[79]={2};
    will_wcp_write_le(batch+1,0x772,4);memcpy(batch+5,body,35);
    will_wcp_write_le(batch+40,0x773,4);memcpy(batch+44,body,35);
    opt.transaction=0x772;
    assert(will_wcp_send(nodes[2].wcp,1,WILL_WCP_MEM_FETCH_BATCH,batch,sizeof batch,&opt,NULL,NULL,NULL)==WILL_WCP_OK);
    advance(1000);assert(rejected==3);
    assert(x[0]==0&&x[1023]==1023);
    /* Ordinary lock/replay never altered the protected page. The existing
       P2P authenticated transfer can still migrate the transparent page. */
    b=(wdsm_result_t){0};
    assert(will_vmem_resolve(m[2],protected_ref,(uintptr_t)y,1200,wdsm_done,&b)==WILL_OK);
    advance(1000);assert(b.calls==1&&b.status==WILL_OK);
    for(unsigned j=0;j<1024;j++)assert(y[j]==j);
    guard_denied(x);
    assert(will_mem_read(m[2],protected_ref,0,out,4)==WILL_ERR_UNSUPPORTED);
    assert(will_mem_read(m[2],ordinary,0,out,4)==WILL_OK&&will_wcp_read_le(out,4)==expect);
    for(unsigned i=1;i<=2;i++){assert(will_runtime_close(nodes[i].runtime)==WILL_OK);nodes[i].runtime=NULL;nodes[i].wcp=NULL;}
    puts("HYBRID HOST PASS: ordinary real WCP FETCH4/4KiB, Apply replay/query/epoch/gen/ownership/lock; protected page0 raw/remote single+batch FETCH/Apply denied and migrated without affecting ordinary");
}