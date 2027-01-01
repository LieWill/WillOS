/* Clocked, authenticated WCP; only workload delay/time below is simulated. */
static void peer_nodes_count(unsigned n) {
    master=1; size=n; wide=true; managed_page=4096;
    for (unsigned id=1;id<=size;++id) {
        cluster_node(id,1);
        assert(will_txn_enable_peer_pages(nodes[id].txn));
        nodes[id].addresses=will_gaddr_create(nodes[id].wcp,nodes[id].txn,0x10000000,4096);
        nodes[id].memory=will_wdsm_memory_create(nodes[id].wcp,nodes[id].txn,nodes[id].addresses);
        assert(nodes[id].memory);
    }
    advance(n==9?3800:1200);
    for (unsigned i=1;i<=size;++i) {
        will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[i].memory,&s));
        assert(s.online);
    }
}
static void peer_nodes(void) { peer_nodes_count(4); }
static will_mem_ref_t peer_object(void) {
    will_mem_ref_t ref; wdsm_result_t r={0};
    assert(will_mem_alloc(nodes[2].memory,4096,&ref,1200,wdsm_done,&r)==WILL_OK);
    advance(450); assert(r.calls==1 && r.status==WILL_OK);
    uint8_t b[4096];
    for (unsigned i=0;i<sizeof(b);++i) b[i]=(uint8_t)(i*73+19);
    assert(will_mem_write(nodes[2].memory,ref,0,b,sizeof(b))==WILL_OK);
    return ref;
}
static void test_peer_small_page(void) {
    peer_nodes();
    will_mem_ref_t ref; wdsm_result_t a={0};
    assert(will_mem_alloc(nodes[2].memory,4,&ref,1200,wdsm_done,&a)==WILL_OK);
    advance(450); assert(a.calls==1 && a.status==WILL_OK);
    uint8_t bytes[4096]; memset(bytes,0xff,sizeof(bytes));
    assert(will_mem_read(nodes[2].memory,ref,0,bytes,sizeof(bytes))==WILL_OK);
    for(unsigned i=0;i<sizeof(bytes);++i) assert(bytes[i]==0);
    bytes[0]=17; bytes[3]=91; bytes[4095]=123;
    assert(will_mem_write(nodes[2].memory,ref,0,bytes,sizeof(bytes))==WILL_OK);
    a=(wdsm_result_t){0};
    assert(will_mem_acquire(nodes[3].memory,ref,1200,wdsm_done,&a)==WILL_OK);
    advance(700); assert(a.calls==1 && a.status==WILL_OK);
    uint8_t received[4096];
    assert(will_mem_read(nodes[3].memory,ref,0,received,sizeof(received))==WILL_OK);
    assert(!memcmp(bytes,received,sizeof(bytes)));
}
static void check_owner_bytes(unsigned id,will_mem_ref_t ref) {
    uint8_t b[4096]; assert(will_mem_read(nodes[id].memory,ref,0,b,sizeof(b))==WILL_OK);
    for (unsigned i=0;i<sizeof(b);++i) assert(b[i]==(uint8_t)(i*73+19));
}
static void test_peer_fast(bool serial) {
    peer_nodes(); will_mem_ref_t ref=peer_object();
    uint32_t leader_packets=0;
    static will_wcp_trace_t trace[9];
    for (unsigned i=1;i<=size;++i) assert(will_wcp_trace_attach(nodes[i].wcp,&trace[i]));
    serial_model=serial; uint64_t start=now;
    wdsm_result_t r={0};
    assert(will_mem_acquire(nodes[3].memory,ref,900,wdsm_done,&r)==WILL_OK);
    for (unsigned i=0;i<900&&!r.calls;++i) advance(1);
    assert(r.calls==1 && r.status==WILL_OK); check_owner_bytes(3,ref);
    will_wcp_trace_t l=trace[1];
    for (unsigned i=WILL_WCP_P2P_ACQUIRE;i<=WILL_WCP_P2P_LOCATION;++i) leader_packets+=l.tx[i]+l.rx[i];
    assert(!leader_packets && !l.tx[WILL_WCP_PREPARE] && !l.tx[WILL_WCP_COMMIT]);
    printf("P2P critical: sim_ms=%llu leader_page_frames=%u total_air_frames=%llu\n",
           (unsigned long long)(now-start),leader_packets,(unsigned long long)air_frames);
    advance(400); uint8_t c=0;
    assert(will_mem_write(nodes[2].memory,ref,0,&c,1)!=WILL_OK);
    /* A fourth node's stale home hint is corrected directly. */
    r=(wdsm_result_t){0}; assert(will_mem_acquire(nodes[4].memory,ref,800,wdsm_done,&r)==WILL_OK);
    advance(500); assert(r.calls==1&&r.status==WILL_OK); check_owner_bytes(4,ref);
    /* Return to the allocation home and use its durable lifecycle CAS. */
    r=(wdsm_result_t){0}; assert(will_mem_acquire(nodes[2].memory,ref,900,wdsm_done,&r)==WILL_OK);
    advance(600); assert(r.calls==1&&r.status==WILL_OK); check_owner_bytes(2,ref);
    r=(wdsm_result_t){0}; assert(will_mem_free(nodes[2].memory,ref,1200,wdsm_done,&r)==WILL_OK);
    advance(500); assert(r.calls==1&&r.status==WILL_OK);
    for (unsigned i=1;i<=size;++i) assert(will_mem_write(nodes[i].memory,ref,0,&c,1)!=WILL_OK);
}
static void test_peer_taken(unsigned mode) {
    taken_cap_mask=mode==2 ? (1u<<3) : UINT16_MAX;
    peer_nodes(); will_mem_ref_t ref=peer_object();
    assert(will_wcp_peer_taken_ack(nodes[2].wcp,3)==(mode!=2));
    assert(will_wcp_peer_taken_ack(nodes[3].wcp,2)==(mode!=2));
    if(mode==1) will_wcp_set_taken_ack(nodes[3].wcp,false);
    if(mode==3) taken_first_busy=true;
    will_wcp_stats_t src0,target0,src1,target1;
    will_wcp_stats(nodes[2].wcp,&src0); will_wcp_stats(nodes[3].wcp,&target0);
    wdsm_result_t r={0};
    assert(will_mem_acquire(nodes[3].memory,ref,900,wdsm_done,&r)==WILL_OK);
    advance(400); assert(r.calls==1 && r.status==WILL_OK); check_owner_bytes(3,ref);
    will_wdsm_peer_stats_t s;
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&!s.frozen);
    uint8_t b=0; assert(will_mem_write(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    will_wcp_stats(nodes[2].wcp,&src1); will_wcp_stats(nodes[3].wcp,&target1);
    assert(!taken_first_busy);
    assert(target1.p2p_taken_ack_tx-target0.p2p_taken_ack_tx==(mode==0));
    if(mode==0) assert(src1.p2p_taken_ack_rx-src0.p2p_taken_ack_rx==1);
    assert(src1.p2p_implicit_ack_tx-src0.p2p_implicit_ack_tx==1);
    assert(target1.p2p_implicit_ack_rx-target0.p2p_implicit_ack_rx==1);
    printf("P2P terminal receipt mode=%u suppress=%llu confirm=%llu\n",mode,
        (unsigned long long)(target1.p2p_taken_ack_tx-target0.p2p_taken_ack_tx),
        (unsigned long long)(src1.p2p_taken_ack_rx-src0.p2p_taken_ack_rx));
}
static void test_peer_lost_ack(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t a={0},b={0};
    drop_src=3; drop_forever=WILL_WCP_P2P_TAKEN;
    duplicate_type=WILL_WCP_P2P_TRANSFER;
    capture_peer_acquire=true;
    assert(will_mem_acquire(nodes[3].memory,ref,700,wdsm_done,&a)==WILL_OK);
    advance(240); assert(a.calls==1 && a.status==WILL_OK); check_owner_bytes(3,ref);
    uint8_t c=0; will_wdsm_peer_stats_t s;
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&s.frozen==1);
    assert(will_mem_read(nodes[2].memory,ref,0,&c,1)!=WILL_OK);
    assert(will_mem_write(nodes[2].memory,ref,0,&c,1)!=WILL_OK);
    /* Model normal late application-level retry of the original ACQUIRE,
     * with a new WCP sequence but the exact same peer transaction and
     * request bytes. No extra TRANSFER is needed once WCP accepted the
     * original page, even though its separate TAKEN remains lost. */
    assert(acquire_transaction);
    const will_wcp_options_t again={WILL_WCP_P0,true,acquire_transaction};
    for (unsigned i=0;i<3;++i) {
        assert(will_wcp_send(nodes[3].wcp,2,WILL_WCP_P2P_ACQUIRE,acquire_body,
            sizeof(acquire_body),&again,NULL,NULL,NULL)==WILL_WCP_OK);
        advance(150);
    }
    assert(will_wdsm_peer_stats(nodes[2].memory,&s) && s.frozen==1 &&
        s.queries>0 && s.data_tx==1);
    /* Give a fourth node the current owner's hint from a previous directory
     * observation only through the actual forwarding protocol (after ACK). */
    isolated=2; advance(1200);
    assert(will_mem_write(nodes[2].memory,ref,0,&c,1)!=WILL_OK);
    assert(will_mem_read(nodes[2].memory,ref,0,&c,1)!=WILL_OK);
    assert(will_mem_acquire(nodes[4].memory,ref,120,wdsm_done,&b)==WILL_OK);
    advance(170); assert(b.calls==1&&b.status==WILL_ERR_TIMEOUT);
    check_owner_bytes(3,ref);
    isolated=drop_forever=drop_src=0; advance(1300);
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&!s.frozen);
    assert(s.data_tx==1 && s.queries>0); /* receipt recovery never recopy */
    check_owner_bytes(3,ref);
    printf("P2P lost TAKEN: page_submissions=%llu, queries=%u\n",
        (unsigned long long)s.data_tx,s.queries);
}
static void test_peer_query_retry(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t a={0};
    will_wdsm_peer_stats_t s={0};
    /* Lose all original WCP data fragments until the first source business
     * status query. Requester's ordinary ACQUIRE retries must not trigger
     * a second full snapshot before that query is issued. */
    drop_src=2; drop_forever=WILL_WCP_P2P_TRANSFER;
    assert(will_mem_acquire(nodes[3].memory,ref,12000,wdsm_done,&a)==WILL_OK);
    for (unsigned i=0;i<6000&&!s.queries;++i) {
        advance(1);
        assert(will_wdsm_peer_stats(nodes[2].memory,&s));
        assert(s.data_tx<=1);
    }
    assert(!a.calls && s.frozen==1 && s.data_tx==1 && s.queries==1);
    uint8_t b=0;
    assert(will_mem_read(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    assert(will_mem_write(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    assert(will_mem_read(nodes[3].memory,ref,0,&b,1)!=WILL_OK);
    drop_src=drop_forever=0;
    /* A matching live wait responds to query with a renewed ACQUIRE, and
     * only then may an uncertain source submit the same frozen bytes. */
    for (unsigned i=0;i<6000&&!a.calls;++i) advance(1);
    assert(a.calls==1 && a.status==WILL_OK); check_owner_bytes(3,ref);
    advance(1000);
    assert(will_mem_write(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&!s.frozen);
    assert(s.data_tx==2 && s.queries>=1 && s.taken==1);
    printf("P2P failed delivery: page_submissions=%llu, queries=%u, finalized=%llu\n",
        (unsigned long long)s.data_tx,s.queries,(unsigned long long)s.taken);
}
static void test_peer_offline(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); uint8_t c=33,d=0;
    isolated=2; advance(1400);
    will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&!s.online);
    assert(will_mem_write(nodes[2].memory,ref,12,&c,1)==WILL_OK);
    assert(will_mem_read(nodes[2].memory,ref,12,&d,1)==WILL_OK && d==33);
    wdsm_result_t b={0};
    assert(will_mem_acquire(nodes[3].memory,ref,2000,wdsm_done,&b)==WILL_OK);
    advance(300); assert(!b.calls);
    assert(will_mem_read(nodes[3].memory,ref,12,&d,1)!=WILL_OK);
    isolated=0; advance(1400); assert(b.calls==1 && b.status==WILL_OK);
    assert(will_mem_read(nodes[3].memory,ref,12,&d,1)==WILL_OK&&d==33);
}

static void test_peer_free_away(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t r={0},f={0}; uint8_t b=0;
    assert(will_mem_acquire(nodes[3].memory,ref,1200,wdsm_done,&r)==WILL_OK);
    advance(300); assert(r.calls==1&&r.status==WILL_OK);
    assert(will_mem_free(nodes[2].memory,ref,800,wdsm_done,&f)!=WILL_OK);
    assert(will_mem_free(nodes[3].memory,ref,1400,wdsm_done,&f)==WILL_OK);
    assert(will_mem_write(nodes[3].memory,ref,0,&b,1)!=WILL_OK);
    advance(1600);
    assert(f.calls==1 && f.status==WILL_OK);
    will_page_entry_t e;
    for (unsigned i=1;i<=size;++i) {
        assert(will_gaddr_query(nodes[i].addresses,r.page,&e)==WILL_OK);
        assert(e.state==WILL_PAGE_FREE && e.generation>ref.generation && !e.owner);
        assert(will_mem_write(nodes[i].memory,ref,0,&b,1)!=WILL_OK);
    }
}
static void test_peer_lock_fetch(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); uint8_t b=0;
    assert(will_mem_peer_lock(nodes[2].memory,ref,true)==WILL_OK);
    isolated=2; advance(1450);
    will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[2].memory,&s) && !s.online);
    assert(will_mem_peer_lock(nodes[2].memory,ref,false)==WILL_ERR_OFFLINE);
    assert(will_mem_read(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    assert(will_mem_write(nodes[2].memory,ref,0,&b,1)!=WILL_OK);
    address_result_t rd={0},to={0}; uint8_t timed=99;
    assert(will_mem_fetch(nodes[3].memory,ref,12,&b,1,2600,memory_done,&rd)==WILL_OK);
    assert(will_mem_fetch(nodes[4].memory,ref,12,&timed,1,150,memory_done,&to)==WILL_OK);
    advance(250); assert(!rd.calls && to.calls==1 && to.status==WILL_ERR_TIMEOUT&&timed==99);
    isolated=0;
    for (unsigned n=0;n<1000;++n) {
        advance(1); will_wdsm_peer_stats(nodes[2].memory,&s);
        if (s.online) break;
    }
    assert(s.online && will_mem_peer_lock(nodes[2].memory,ref,false)==WILL_OK);
    advance(600); if (!rd.calls || rd.status!=WILL_OK) printf("deferred fetch calls=%u status=%u byte=%u at %llu\n",rd.calls,rd.status,b,(unsigned long long)now);
    assert(rd.calls==1&&rd.status==WILL_OK&&b==(uint8_t)(12*73+19));
}
static void test_peer_chain(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t a={0},b={0};
    drop_src=3; drop_forever=WILL_WCP_P2P_TAKEN; duplicate_type=WILL_WCP_P2P_TRANSFER;
    assert(will_mem_acquire(nodes[3].memory,ref,900,wdsm_done,&a)==WILL_OK);
    advance(180); assert(a.calls==1 && a.status==WILL_OK);
    /* No injected caller hint: repair via authenticated holder discovery or
     * the background receipt checkpoint; neither may thaw the old source. */
    assert(will_mem_acquire(nodes[4].memory,ref,2000,wdsm_done,&b)==WILL_OK);
    advance(1300); assert(b.calls==1 && b.status==WILL_OK); check_owner_bytes(4,ref);
    will_wdsm_peer_stats_t s; uint8_t z=0;
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&s.frozen==1);
    assert(will_mem_write(nodes[2].memory,ref,0,&z,1)!=WILL_OK);
    assert(will_mem_write(nodes[3].memory,ref,0,&z,1)!=WILL_OK);
    drop_src=drop_forever=0; advance(1500);
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&!s.frozen); check_owner_bytes(4,ref);
    assert(a.calls==1&&b.calls==1);
}
static void test_peer_reboot(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t a={0};
    drop_src=3; drop_forever=WILL_WCP_P2P_TAKEN;
    assert(will_mem_acquire(nodes[3].memory,ref,900,wdsm_done,&a)==WILL_OK);
    advance(200); assert(a.calls==1&&a.status==WILL_OK);
    /* Volatile token was accepted at T; losing that RAM cannot thaw S. */
    drop_src=drop_forever=0;
    cluster_node(3,2); assert(will_txn_enable_peer_pages(nodes[3].txn));
    nodes[3].addresses=will_gaddr_create(nodes[3].wcp,nodes[3].txn,0x10000000,4096);
    nodes[3].memory=will_wdsm_memory_create(nodes[3].wcp,nodes[3].txn,nodes[3].addresses);
    assert(nodes[3].memory); advance(1800);
    uint8_t b=0; will_wdsm_peer_stats_t s;
    assert(will_wdsm_peer_stats(nodes[2].memory,&s)&&s.frozen==1);
    for (unsigned i=1;i<=size;++i) assert(will_mem_write(nodes[i].memory,ref,0,&b,1)!=WILL_OK);
    wdsm_result_t r={0};
    assert(will_mem_acquire(nodes[4].memory,ref,300,wdsm_done,&r)==WILL_OK);
    advance(450); assert(r.calls==1 && r.status!=WILL_OK);
}
static bool bad_page_sender(will_wcp_t *net,const will_wcp_message_t *msg,void *ctx) {
    (void)ctx; if (msg->type!=WILL_WCP_P2P_ACQUIRE || msg->length!=32) return false;
    static unsigned count_bad;
    uint8_t data[36+4096]={0}; memcpy(data,msg->data,32); memset(data+36,0x43,4096);
    const will_wcp_options_t opt={WILL_WCP_P1,true,msg->transaction};
    size_t bytes=sizeof(data)-((count_bad++%2)==0); /* first truncated, then bad CRC */
    return will_wcp_send(net,msg->peer,WILL_WCP_P2P_TRANSFER,data,bytes,&opt,NULL,NULL,NULL)==WILL_WCP_OK;
}
static void test_peer_crc_timeout(void) {
    peer_nodes(); will_mem_ref_t ref=peer_object(); wdsm_result_t a={0};
    assert(will_wcp_register(nodes[2].wcp,WILL_WCP_P2P_ACQUIRE,NULL,NULL));
    assert(will_wcp_register(nodes[2].wcp,WILL_WCP_P2P_ACQUIRE,bad_page_sender,NULL));
    assert(will_mem_acquire(nodes[3].memory,ref,450,wdsm_done,&a)==WILL_OK);
    advance(700);
    assert(a.calls==1&&a.status==WILL_ERR_TIMEOUT);
    will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[3].memory,&s) && !s.published);
    uint8_t b=0; assert(will_mem_read(nodes[3].memory,ref,0,&b,1)!=WILL_OK);
}
static void test_peer_bench(bool peer) {
    if (peer) peer_nodes();
    else {
        master=1; size=4; wide=true; managed_page=4096;
        for (unsigned i=1;i<=size;++i) managed_node(i,1);
        advance(1200);
    }
    will_mem_ref_t ref=peer_object();
    serial_model=true; uint64_t elapsed[12], sum=0, frames=0;
    for (unsigned i=0;i<12;++i) {
        unsigned dst=(i&1)?2:3; wdsm_result_t r={0};
        uint64_t start=now,af=air_frames;
        assert(will_mem_acquire(nodes[dst].memory,ref,2400,wdsm_done,&r)==WILL_OK);
        for (unsigned n=0;!r.calls && n<2400;++n) advance(1);
        assert(r.calls==1&&r.status==WILL_OK); check_owner_bytes(dst,ref);
        elapsed[i]=now-start; sum+=elapsed[i]; frames+=air_frames-af;
        advance(200+(i*17)%113);
    }
    for (unsigned i=0;i<12;++i) for (unsigned j=i+1;j<12;++j) if (elapsed[j]<elapsed[i]) {
        uint64_t v=elapsed[i]; elapsed[i]=elapsed[j]; elapsed[j]=v;
    }
    printf("%s same four-node 6-Mbit/s serialized synthetic medium; n=12 mean_ms=%.2f median_ms=%.1f p95_ms=%llu air_frames_per_callback=%.2f (includes background)\n",
        peer?"peer":"legacy",(double)sum/12,(elapsed[5]+elapsed[6])/2.0,
        (unsigned long long)elapsed[11],(double)frames/12);
}


#include "willos/runtime/access.h"
/* Same-peer transfers on a single serialized synthetic medium, not RF.
 * Compare width 1/2/4 and optional fourth descriptor with identical pages.
 * Distinct per-page payload proves callback/ref pairing in both directions. */
typedef struct { wdsm_result_t result; uint64_t completed; } pipeline_result_t;
static void pipeline_done(will_status_t status,will_page_id_t page,void *ctx) {
    pipeline_result_t *r=ctx; wdsm_done(status,page,&r->result); r->completed=now;
}
static void test_peer_pipeline(bool candidate,unsigned width,bool fault) {
    peer_nodes();
    will_mem_ref_t refs[4]; uint8_t bytes[4096],got[4096];
    for (unsigned i=0;i<4;++i) {
        refs[i]=peer_object();
        for(unsigned k=0;k<sizeof bytes;++k)bytes[k]=(uint8_t)(i*31+k*13);
        assert(will_mem_write(nodes[2].memory,refs[i],0,bytes,sizeof bytes)==WILL_OK);
    }
    assert(will_mem_peer_pipeline(nodes[2].memory,candidate));
    assert(will_mem_peer_pipeline(nodes[3].memory,candidate));
    serial_model=true;
    uint64_t start=now,frames=air_frames;
    if (fault) {
        assert(will_mem_peer_lock(nodes[2].memory,refs[0],true)==WILL_OK);
        drop_src=3; drop_forever=WILL_WCP_P2P_TAKEN;
    }
    pipeline_result_t r[4]={0};
    unsigned next=0,complete=0,peak=0;
    for(unsigned tick=0;tick<3000;++tick) {
        unsigned active=next-complete;
        while(next<4 && active<width) {
            will_status_t st=will_mem_acquire(nodes[3].memory,refs[next],2400,pipeline_done,r+next);
            if (st==WILL_ERR_BUSY) break;
            assert(st==WILL_OK);
            ++next;++active;
        }
        if (active>peak)peak=active;
        if (tick==0) {
            pipeline_result_t dupe={0};
            assert(next==(width==4&&!candidate?3:width));
            assert(will_mem_acquire(nodes[3].memory,refs[0],2400,pipeline_done,&dupe)==WILL_ERR_BUSY);
            will_mem_ref_t stale=refs[0]; ++stale.generation;
            assert(will_mem_acquire(nodes[3].memory,stale,2400,pipeline_done,&dupe)==WILL_ERR_STALE);
            assert(!will_mem_peer_pipeline(nodes[3].memory,!candidate));
        }
        if (fault && tick==250) {
            will_wdsm_peer_stats_t s; uint8_t c=17;
            assert(will_wdsm_peer_stats(nodes[2].memory,&s) && s.frozen>=1);
            assert(!r[0].result.calls);
            for(unsigned i=0;i<4;++i)assert(will_mem_write(nodes[2].memory,refs[i],0,&c,1)!=WILL_OK);
            drop_src=drop_forever=0;
            assert(will_mem_peer_lock(nodes[2].memory,refs[0],false)==WILL_OK);
        }
        advance(1);
        complete=0;
        for(unsigned i=0;i<4;++i) {
            assert(r[i].result.calls<=1);
            complete+=r[i].result.calls;
        }
        if(complete==4)break;
    }
    assert(complete==4);
    for(unsigned i=0;i<4;++i){
        assert(r[i].result.status==WILL_OK);
        assert(will_mem_read(nodes[3].memory,refs[i],0,got,sizeof got)==WILL_OK);
        for(unsigned k=0;k<sizeof got;++k)assert(got[k]==(uint8_t)(i*31+k*13));
        uint8_t c=0;
        assert(will_mem_write(nodes[2].memory,refs[i],0,&c,1)!=WILL_OK);
    }
    will_wdsm_peer_stats_t target,source;
    assert(will_wdsm_peer_stats(nodes[3].memory,&target));
    assert(will_wdsm_peer_stats(nodes[2].memory,&source));
    printf("peer_pipeline,candidate=%u,width=%u,fault=%u,peak=%u,elapsed=%llu,frames=%llu,early_stage=%u,credit_promote=%u\n",
        candidate,width,fault,peak,(unsigned long long)(now-start),(unsigned long long)(air_frames-frames),
        target.pipeline_early_stages,source.pipeline_credit_promotions);
    if(candidate)assert(target.pipeline_early_stages==4);
    else assert(!target.pipeline_early_stages && !source.pipeline_credit_promotions);
    advance(1800);
    assert(will_wdsm_peer_stats(nodes[2].memory,&source)&&!source.frozen);
    assert(will_wdsm_peer_stats(nodes[3].memory,&target)&&!target.waiting);
    assert(will_mem_peer_pipeline(nodes[3].memory,!candidate));
}
static void test_peer_runtime(void) {
    master=1; size=4; wide=true;
    will_wdsm_memory_t *mem[5]={0};
    for(unsigned i=1;i<=size;++i) {
        will_runtime_config_t cfg={.master=master,.roster=15,.base=0x10000000,
            .page_size=4096,.peer_pages=true,.network=node_config(i,1,false)};
        nodes[i].runtime=will_runtime_open(&cfg); assert(nodes[i].runtime);
        nodes[i].wcp=will_runtime_transport(nodes[i].runtime);
        mem[i]=will_runtime_memory(nodes[i].runtime);
    }
    advance(1800);
    will_mem_ref_t ref; wdsm_result_t r={0};
    assert(will_mem_alloc(mem[2],4096,&ref,1500,wdsm_done,&r)==WILL_OK);
    advance(450); assert(r.calls==1&&r.status==WILL_OK);
    uint8_t bytes[4]={65,32,99,18},out[4]={0};
    assert(will_mem_write(mem[2],ref,184,bytes,4)==WILL_OK);
    r=(wdsm_result_t){0}; assert(will_mem_acquire(mem[3],ref,1000,wdsm_done,&r)==WILL_OK);
    advance(350); assert(r.calls==1&&r.status==WILL_OK);
    assert(will_mem_read(mem[3],ref,184,out,4)==WILL_OK&&!memcmp(out,bytes,4));
    isolated=3; advance(1450);
    will_access_request_t q={.ref=ref,.offset=184,.length=4,.intent=WILL_ACCESS_LOCAL_WRITE};
    will_access_plan_t plan;
    assert(!will_mem_peer_online(mem[3]) && will_runtime_access_plan(nodes[3].runtime,&q,&plan)==WILL_OK &&
           plan.route==WILL_ACCESS_WRITE);
    assert(will_mem_write(mem[3],ref,184,bytes,4)==WILL_OK);
    r=(wdsm_result_t){0}; assert(will_mem_acquire(mem[4],ref,2800,wdsm_done,&r)==WILL_OK);
    advance(200); assert(!r.calls); isolated=0; advance(1700);
    assert(r.calls==1 && r.status==WILL_OK);
    assert(will_mem_read(mem[4],ref,184,out,4)==WILL_OK&&!memcmp(out,bytes,4));
    for(unsigned i=1;i<=size;++i) {
        assert(will_runtime_close(nodes[i].runtime)==WILL_OK);
        nodes[i].runtime=NULL; nodes[i].wcp=NULL;
    }
}

/* Linux host simulation: distinct per-node process aliases represent the
 * same logical address. Never interpret this as C61 PMA verification. */
static int guard_fault[2], guard_wake[2];
static uintptr_t guard_expected;
static void guarded_signal(int sig, siginfo_t *info, void *ctx) {
    (void)ctx;
    uintptr_t addr=(uintptr_t)info->si_addr;
    char ok=0;
    if (sig!=SIGSEGV || info->si_code!=SEGV_ACCERR ||
        addr<guard_expected || addr-guard_expected>=4096 ||
        write(guard_fault[1],&addr,sizeof(addr))!=sizeof(addr) ||
        read(guard_wake[0],&ok,1)!=1 || ok!='Y') _exit(101);
}
typedef struct { volatile uint32_t *p; unsigned phase; uint32_t sum; } guard_job_t;
static void *guard_worker(void *arg) {
    guard_job_t *j=arg;
    if (j->phase==0)
        for (uint32_t i=0;i<1024;++i) j->p[i]=i;
    else if (j->phase==1)
        for (uint32_t i=0;i<1024;++i) j->p[i]*=2;
    else {
        for (uint32_t i=0;i<1024;++i) {
            uint32_t v=j->p[i];
            assert(v==2*i);
            j->sum+=v;
        }
    }
    return NULL;
}
/* A stale or forbidden VA must actually fault, not merely fail an API. */
static void guard_denied(const volatile uint32_t *ptr) {
    pid_t pid=fork();
    assert(pid>=0);
    if (!pid) {
        signal(SIGSEGV,SIG_DFL);
        volatile uint32_t v=*ptr;
        (void)v;
        _exit(0);
    }
    int status;
    assert(waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGSEGV);
}
/* Faulting worker executes ordinary loads/stores. Only the owner resolves. */
static void guard_run(will_wdsm_memory_t *m,will_mem_ref_t ref,
                      guard_job_t *j,volatile uint32_t *other) {
    pthread_t t;
    guard_expected=(uintptr_t)j->p;
    assert(pthread_create(&t,NULL,guard_worker,j)==0);
    uintptr_t fault;
    assert(read(guard_fault[0],&fault,sizeof(fault))==sizeof(fault));
    wdsm_result_t r={0};
    assert(will_vmem_resolve(m,ref,fault,1500,wdsm_done,&r)==WILL_OK);
    for(unsigned n=0;n<1500&&!r.calls;++n) advance(1);
    assert(r.calls==1 && r.status==WILL_OK);
    if(other) guard_denied(other);  /* before destination starts writing */
    assert(write(guard_wake[1],"Y",1)==1 && pthread_join(t,NULL)==0);
}
static void test_peer_guarded(void) {
    const unsigned dst=WILL_WCP_MAX_NODES==9?9:3;
    peer_nodes_count(dst==9?9:4);
    will_wdsm_memory_t *a=nodes[2].memory,*b=nodes[dst].memory;
    assert(will_mem_enable_peer_guarded(a) && will_mem_enable_peer_guarded(b));
    assert(!will_mem_enable_peer_guarded(a));
    wdsm_result_t r={0};
    will_mem_ref_t ref;
    assert(will_mem_alloc(a,4096,&ref,1500,wdsm_done,&r)==WILL_OK);
    advance(900); assert(r.calls==1 && r.status==WILL_OK);
    guard_job_t x={.p=will_mem_peer_guarded_pointer(a,ref)},
                y={.p=will_mem_peer_guarded_pointer(b,ref),.phase=1};
    assert(x.p && y.p && x.p!=y.p);
    guard_denied(x.p); guard_denied(y.p);
    assert(pipe(guard_fault)==0 && pipe(guard_wake)==0);
    struct sigaction prev,sa={.sa_sigaction=guarded_signal,.sa_flags=SA_SIGINFO};
    sigemptyset(&sa.sa_mask); assert(!sigaction(SIGSEGV,&sa,&prev));
    guard_run(a,ref,&x,y.p);
    assert(x.p[1023]==1023);
    assert(will_mem_peer_lock(a,ref,true)==WILL_OK); guard_denied(x.p);
    assert(will_mem_peer_lock(a,ref,false)==WILL_OK);
    r=(wdsm_result_t){0};
    assert(will_vmem_resolve(a,ref,(uintptr_t)x.p,100,wdsm_done,&r)==WILL_OK &&
           r.calls==1 && r.status==WILL_OK);
    assert(x.p[1023]==1023);
    /* Lose TAKEN: source still must stay inaccessible; target may publish. */
    drop_src=dst; drop_forever=WILL_WCP_P2P_TAKEN;
    guard_run(b,ref,&y,x.p);
    assert(y.p[1023]==2046);
    guard_denied(x.p);
    will_wdsm_peer_stats_t stats;
    assert(will_wdsm_peer_stats(a,&stats) && stats.frozen==1);
    isolated=2; advance(1300); guard_denied(x.p);
    isolated=drop_src=drop_forever=0; advance(2200);
    assert(will_wdsm_peer_stats(a,&stats)&&!stats.frozen);
    x.phase=2;
    guard_run(a,ref,&x,y.p);
    assert(x.sum==1047552);
    advance(500); guard_denied(y.p);
    r=(wdsm_result_t){0};
    assert(will_mem_free(a,ref,1500,wdsm_done,&r)==WILL_OK);
    guard_denied(x.p);
    advance(1200); assert(r.calls==1&&r.status==WILL_OK);
    will_mem_ref_t stale=ref;
    r=(wdsm_result_t){0};
    assert(will_mem_alloc(a,4096,&ref,1500,wdsm_done,&r)==WILL_OK);
    advance(1200); assert(r.calls==1&&r.status==WILL_OK);
    assert(stale.address==ref.address && stale.generation!=ref.generation);
    r=(wdsm_result_t){0};
    assert(will_vmem_resolve(a,stale,(uintptr_t)x.p,500,wdsm_done,&r)!=WILL_OK);
    assert(!r.calls); guard_denied(x.p);
    assert(will_vmem_resolve(a,ref,(uintptr_t)x.p+4096,500,wdsm_done,&r)==WILL_ERR_INVALID);
    assert(!sigaction(SIGSEGV,&prev,NULL));
    for(unsigned i=0;i<2;++i) {close(guard_fault[i]);close(guard_wake[i]);}
    printf("guarded peer PASS nodes=%u sum=%u native faults=3 ACK loss/partition/stale/locked denied\n",size,x.sum);
}
