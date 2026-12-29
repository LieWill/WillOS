/* Independent RAM-only network test; include after standard runtime fixtures. */
/* Route through normal serial-model send, then suppress delivery of one
 * accepted CODE_DATA fragment. Airtime and sender acceptance still count. */
static int plan_drop_fragment=-1;
static bool plan_drop_carrier;
static will_wcp_status_t plan_send(void *ctx, const uint8_t address[6],
    const uint8_t *data, size_t length) {
    unsigned before=count;
    will_wcp_status_t rc=send_frame(ctx,address,data,length);
    if (rc==WILL_WCP_OK && (plan_drop_fragment>=0||plan_drop_carrier) && count==before+1) {
        will_wcp_header_t h; size_t header;
        assert(will_wcp_inspect(data,length,&h,&header));
        if (h.type==WILL_WCP_CODE_DATA && h.fragment==(unsigned)plan_drop_fragment) {
            --count;
            plan_drop_fragment=-1;
        } else if(plan_drop_carrier&&h.type==WILL_WCP_CODE_REQ&&(h.flags&WILL_WCP_PIGGYBACK)){
            --count;plan_drop_carrier=false;
        }
    }
    return rc;
}
typedef struct { unsigned offset, length, calls; } plan_result_t;
static void plan_data(will_wcp_rpc_result_t rc, const uint8_t *data, size_t size, void *ctx) {
    plan_result_t *r=ctx;
    assert(rc==WILL_WCP_RPC_OK && size==r->length);
    for (unsigned i=0;i<size;i++) assert(data[i]==(uint8_t)((r->offset+i)*37u));
    r->calls++;
}
static void plan_denied(will_wcp_rpc_result_t rc, const uint8_t *data, size_t length, void *ctx) {
    (void)data;
    assert(rc!=WILL_WCP_RPC_OK && !length);
    ++*(unsigned*)ctx;
}
/* Owner callback may chain the next request only when the application has
 * explicitly reserved all distinct destinations. This RAM-only test owns a
 * full page; the production Flash loader's two-buffer contract is not
 * relaxed. rpc_complete has released the old pending slot first. */
typedef struct {
    const will_code_page_t *page;
    will_code_pull_plan_t plan;
    unsigned offset, length, requests;
    bool done, valid;
    uint8_t *output;
} owner_chain_t;
static void owner_chain_reply(will_wcp_rpc_result_t rc,const uint8_t *data,size_t len,void *ctx){
    owner_chain_t *r=ctx;
    if(rc!=WILL_WCP_RPC_OK||len!=r->length){r->done=true;return;}
    memcpy(r->output+r->offset,data,len);
    r->offset+=(unsigned)len;
    if(r->offset==WILL_CODE_SIZE){
        r->valid=will_wcode_page_matches_digest(r->page,r->output,WILL_CODE_SIZE);
        r->done=true;return;
    }
    r->length=will_wcode_plan_length(&r->plan,WILL_CODE_SIZE,r->offset);
    if(!r->length){r->done=true;return;}
    will_wcp_status_t q=will_runtime_page_request(nodes[1].runtime,r->page,r->offset,r->length,3000,owner_chain_reply,r);
    if(q==WILL_WCP_OK)r->requests++;else r->done=true;
}
static void owner_chain_test(const will_code_page_t *page,bool lose){
    static uint8_t out[WILL_CODE_SIZE];
    memset(out,0xa5,sizeof out);
    owner_chain_t r={.page=page,.plan=will_runtime_page_plan(nodes[1].runtime,page,false),.requests=1,.output=out};
    r.length=will_wcode_plan_length(&r.plan,WILL_CODE_SIZE,0);
    assert(r.length==8184);
    will_wcp_stats_t pre,post;will_wcp_stats(nodes[1].wcp,&pre);
    uint64_t ack0=air_types[WILL_WCP_ACK],req0=air_types[WILL_WCP_CODE_REQ];
    plan_drop_carrier=lose;
    assert(will_runtime_page_request(nodes[1].runtime,page,0,r.length,3000,owner_chain_reply,&r)==WILL_WCP_OK);
    for(unsigned i=0;i<25000&&!r.done;i++)advance(1);
    assert(r.done&&r.valid&&r.requests==9&&r.offset==WILL_CODE_SIZE&&!plan_drop_carrier);
    advance(100);
    will_wcp_stats(nodes[1].wcp,&post);
    uint64_t attached=post.piggyback_tx-pre.piggyback_tx,replay=post.piggyback_reused-pre.piggyback_reused;
    printf("owner_chain,loss=%u,rpc=%u,req_frames=%llu,attached=%llu,reused=%llu,standalone_ACK=%llu\n",
        (unsigned)lose,r.requests,(unsigned long long)(air_types[WILL_WCP_CODE_REQ]-req0),(unsigned long long)attached,
        (unsigned long long)replay,(unsigned long long)(air_types[WILL_WCP_ACK]-ack0));
    assert(attached>=7&&attached<=8);
    if(lose)assert(replay&&air_types[WILL_WCP_CODE_REQ]>req0+9);
    else assert(air_types[WILL_WCP_CODE_REQ]==req0+9);
}
static void test_wcode_plan(bool piggy) {
    size=2; master=1; wide=true; serial_model=true;
    static uint8_t code_data[WILL_CODE_SIZE];
    for (unsigned i=0;i<sizeof code_data;i++) code_data[i]=(uint8_t)(i*37u);
    will_code_page_t page={.unit={.id=5,.version=1,.provider=2,.abi=1,
        .logical_address=WILL_CODE_BASE,.byte_size=sizeof code_data}};
    assert(SHA256(code_data,sizeof code_data,page.unit.sha256));
    const will_code_manifest_t pages={.pages=&page,.count=1};
    const will_runtime_code_t blob={5,code_data,sizeof code_data};
    will_runtime_config_t config={.network=node_config(2,1,false),.master=1,
        .roster=3,.page_size=4096,.pages=&pages,.images=&blob,.image_count=1};
    config.network.transport.send=plan_send;
    config.network.piggyback=piggy;
    nodes[2].runtime=will_runtime_open(&config);
    assert(nodes[2].runtime);
    nodes[2].wcp=will_runtime_transport(nodes[2].runtime);
    config.network=node_config(1,1,false);
    config.network.transport.send=plan_send;
    config.network.piggyback=piggy;
    config.image_count=0;
    nodes[1].runtime=will_runtime_open(&config);
    assert(nodes[1].runtime);
    nodes[1].wcp=will_runtime_transport(nodes[1].runtime);
    advance(1000);
    assert(will_runtime_state(nodes[1].runtime)==WILL_RUNTIME_ACTIVE);
    assert(will_runtime_state(nodes[2].runtime)==WILL_RUNTIME_ACTIVE);
    for (unsigned enabled=0; enabled<2; ++enabled) {
        const will_code_pull_plan_t plan=will_runtime_page_plan(nodes[1].runtime,&page,enabled);
        assert(plan.batch==(enabled?7188u:8184u));
        unsigned requests=0;
        uint64_t req0=air_types[WILL_WCP_CODE_REQ], data0=air_types[WILL_WCP_CODE_DATA], ack0=air_types[WILL_WCP_ACK];
        will_wcp_stats_t before;will_wcp_stats(nodes[1].wcp,&before);
        for (unsigned offset=0;offset<WILL_CODE_SIZE;) {
            unsigned n=will_wcode_plan_length(&plan,WILL_CODE_SIZE,offset);
            assert(n);
            plan_result_t result={offset,n,0};
            assert(will_runtime_page_request(nodes[1].runtime,&page,offset,n,3000,plan_data,&result)==WILL_WCP_OK);
            for (unsigned wait=0;wait<3000&&!result.calls;wait++) advance(1);
            assert(result.calls==1);
            offset+=n;
            requests++;
        }
        advance(100);
        uint64_t req=air_types[WILL_WCP_CODE_REQ]-req0, data=air_types[WILL_WCP_CODE_DATA]-data0;
        printf("wcode_plan,%u,rpc=%u,req=%llu,data=%llu\n",enabled,requests,
            (unsigned long long)req,(unsigned long long)data);
        assert(requests==9 && req==9 && data==(enabled?46u:49u));
        if(piggy){
            will_wcp_stats_t after;will_wcp_stats(nodes[1].wcp,&after);
            uint64_t attached=after.piggyback_tx-before.piggyback_tx;
            printf("wcode_piggy,plan=%u,attached=%llu,standalone_ACK=%llu\n",enabled,(unsigned long long)attached,(unsigned long long)(air_types[WILL_WCP_ACK]-ack0));
            assert(attached>=1 && attached<=9);
        }
    }
    if(piggy){owner_chain_test(&page,false);owner_chain_test(&page,true);}
    /* Loss of first, middle, final fragment recovers without changing data. */
    for (unsigned f=0; f<5; f+=2) {
        plan_drop_fragment=(int)f;
        plan_result_t result={0,7188,0};
        assert(will_runtime_page_request(nodes[1].runtime,&page,0,7188,3000,plan_data,&result)==WILL_WCP_OK);
        for (unsigned wait=0;wait<3000&&!result.calls;wait++) advance(1);
        assert(result.calls==1 && plan_drop_fragment<0);
        advance(100);
    }
    /* A different manifest digest is denied while transport remains live. */
    will_code_page_t wrong=page;
    wrong.unit.sha256[0]^=1;
    unsigned denied=0;
    assert(will_runtime_page_request(nodes[1].runtime,&wrong,0,7188,3000,plan_denied,&denied)==WILL_WCP_OK);
    for (unsigned wait=0;wait<3000&&!denied;wait++) advance(1);
    assert(denied==1);
    isolated=2;
    advance(4000);
    assert(!will_runtime_page_plan(nodes[1].runtime,&page,true).batch);
    assert(will_runtime_page_request(nodes[1].runtime,&page,0,7188,3000,plan_data,NULL)==WILL_WCP_OFFLINE);
    for (unsigned id=1;id<=2;++id) {
        assert(will_runtime_close(nodes[id].runtime)==WILL_OK);
        nodes[id].runtime=NULL;
        nodes[id].wcp=NULL;
    }
}
