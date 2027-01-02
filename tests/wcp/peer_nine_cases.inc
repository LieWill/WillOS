#include "../../firmware/components/will_txn/src/txn_internal.h" /* fault-inject one replica only */
/* Controlled radio cutpoints plus deterministic randomized schedules. */
typedef struct {
    will_mem_ref_t ref;
    uint8_t expected[4096];
    unsigned holder,last;
    uint16_t forbid;
    bool active;
} nine_watch_t;
static nine_watch_t watch[3];
static bool nine_qos_candidate;
static will_wcp_trace_t nine_bidi_trace[10];
static void nine_fail(const char *what,unsigned pg,unsigned id) {
    fprintf(stderr,"9-node seed=%u t=%llu p=%u node=%u cut=%x: %s\n",
        nf.seed,(unsigned long long)now,pg,id,nf.cut,what); abort();
}
static void nine_observe(void) {
    if (!nf.active) return;
    ++nf.snapshots;
    for (unsigned p=0;p<3;++p) {
        nine_watch_t *w=watch+p; if (!w->active) continue;
        unsigned visible=0;
        for (unsigned i=1;i<=size;++i) {
            uint32_t v=0;
            bool rd=will_mem_read(nodes[i].memory,w->ref,0,&v,sizeof(v))==WILL_OK;
            bool wr=will_mem_write(nodes[i].memory,w->ref,0,w->expected,sizeof(v))==WILL_OK;
            if (rd!=wr) nine_fail("read/write authority disagree",p,i);
            if (!rd) continue;
            if (w->forbid&will_member_bit(i)) nine_fail("frozen or locked source exposed",p,i);
            if (visible) nine_fail("two owners simultaneously accessible",p,i);
            if (memcmp(&v,w->expected,sizeof(v))) nine_fail("old application revision",p,i);
            visible=i;
        }
        w->holder=visible;
        if (visible && visible!=w->last) {
            uint8_t bytes[4096];
            if (will_mem_read(nodes[visible].memory,w->ref,0,bytes,sizeof(bytes))!=WILL_OK ||
                memcmp(bytes,w->expected,sizeof(bytes))) nine_fail("page payload mismatch",p,visible);
            /* Advance application revision at each new owner; a byte-identical
             * initial page alone would miss rollbacks after multiple handoffs. */
            w->last=visible; ++nf.transitions; ++w->expected[0]; ++w->expected[1513];
            if (will_mem_write(nodes[visible].memory,w->ref,0,w->expected,4096)!=WILL_OK)
                nine_fail("owner could not publish test revision",p,visible);
        }
    }
}
static void nine_node(unsigned i,unsigned boot,bool quorum) {
    cluster_node(i,boot);
    if(nine_qos_candidate)assert(will_wcp_set_peer_fairness(nodes[i].wcp,true));
    assert(will_txn_enable_peer_pages(nodes[i].txn));
    if (quorum) assert(will_txn_set_policy(nodes[i].txn,WILL_MEMBER_QUORUM));
    nodes[i].addresses=will_gaddr_create(nodes[i].wcp,nodes[i].txn,0x10000000,4096);
    nodes[i].memory=will_wdsm_memory_create(nodes[i].wcp,nodes[i].txn,nodes[i].addresses);
    assert(nodes[i].memory);
    if (nine_bidi_candidate) {
        memset(&nine_bidi_trace[i],0,sizeof(nine_bidi_trace[i]));
        assert(will_wcp_set_bulk_rto_floor(nodes[i].wcp,40));
        assert(will_wcp_set_single_fast(nodes[i].wcp,true));
        assert(will_wcp_trace_attach(nodes[i].wcp,&nine_bidi_trace[i]));
    }
    if (nine_candidate) {
        assert(will_mem_peer_fault_fifo(nodes[i].memory,true));
        assert(will_mem_peer_fault_fifo_enabled(nodes[i].memory));
    }
}
static void nine_init(bool quorum) {
    _Static_assert(WILL_WCP_MAX_NODES==9&&sizeof(will_node_mask_t)==2,"nine-member ABI required");
    master=1; size=9; wide=true; managed_page=4096;
    for(unsigned i=1;i<=size;++i) nine_node(i,1,quorum);
    advance(3800);
    for(unsigned i=1;i<=size;++i) {
        const will_member_view_t *v=will_txn_view(nodes[i].txn); will_wdsm_peer_stats_t s;
        assert(v->roster==0x1ff && v->epoch[9] && v->epoch[1] &&
            will_wdsm_peer_stats(nodes[i].memory,&s)&&s.online);
    }
    assert(will_txn_participants(nodes[1].txn)==0x1ff);
    if (nine_candidate) {
        for (unsigned i=1;i<=size;++i) for (unsigned j=1;j<=size;++j) {
            if (i==j) continue;
            will_wcp_node_status_t s;
            assert(will_wcp_node_status(nodes[i].wcp,j,&s) && s.online &&
                   s.compact && s.control_bundle && will_wcp_peer_multifrag(nodes[i].wcp,j));
        }
    }
    nf.active=true;
}
static void nine_obj(unsigned idx,unsigned src) {
    nine_watch_t *w=watch+idx; wdsm_result_t a={0};
    assert(will_mem_alloc(nodes[src].memory,4096,&w->ref,3000,wdsm_done,&a)==WILL_OK);
    advance(900); assert(a.calls==1&&a.status==WILL_OK);
    for(unsigned n=0;n<4096;++n) w->expected[n]=(uint8_t)(n*29+idx*33+src);
    assert(will_mem_write(nodes[src].memory,w->ref,0,w->expected,4096)==WILL_OK);
    w->last=w->holder=src; w->active=true; nine_observe();
}
static void nine_partition(unsigned mask,bool separate) {
    nf.cut=mask; nf.separate=separate; ++nf.cuts;
}
static void nine_heal(void) { nf.cut=0; nf.type=0; nf.random=false; }
static void nine_idle(unsigned limit,bool available) {
    nine_heal(); unsigned stable=0;
    for (unsigned n=0;n<limit;++n) {
        advance(1); if (n%10) continue;
        bool clear=true;
        for (unsigned i=1;i<=size;++i) {
            will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[i].memory,&s));
            if(!s.online || s.frozen || s.waiting) clear=false;
        }
        for (unsigned i=0;i<3;++i) if(watch[i].active && !watch[i].holder) clear=false;
        if(clear && ++stable>=10) return;
        if(!clear) stable=0;
    }
    if(available) nine_fail("no convergence after healing",0,0);
}
static void nine_request(unsigned dst,unsigned p,unsigned timeout,wdsm_result_t *r) {
    assert(will_mem_acquire(nodes[dst].memory,watch[p].ref,timeout,wdsm_done,r)==WILL_OK);
}
static void nine_replay(void) {
    assert(nf.captured && nf.cap_count==nf.cap_total && count+nf.cap_total<sizeof(packets)/sizeof(packets[0]));
    for(unsigned i=nf.cap_total;i--;) {
        packet_t p=nf.held[i]; p.due=now+1; packets[count++]=p;
    }
}
static void nine_random(uint32_t seed) {
    nf.rng=nf.seed=seed; nine_init(false);
    for(unsigned p=0;p<3;++p) nine_obj(p,2+p*3);
    wdsm_result_t callbacks[24][3] = {0};
    bool queued[24][3]={{0}};
    for(unsigned round=0;round<24;++round) {
        unsigned a=1+nine_rand()%size, b=1+nine_rand()%size;
        nine_partition(will_member_bit(a)|(round%3==0?will_member_bit(b):0),round%4==0);
        nf.random=true;
        for(unsigned p=0;p<3;++p) {
            unsigned dst=1+nine_rand()%size;
            if(dst==watch[p].holder) dst=dst%size+1;
            will_status_t st=will_mem_acquire(nodes[dst].memory,watch[p].ref,
                130+nine_rand()%420,wdsm_done,&callbacks[round][p]);
            queued[round][p]=st==WILL_OK;
            assert(st==WILL_OK || st==WILL_ERR_BUSY);
        }
        advance(90+nine_rand()%280);
        nine_partition(0,false); advance(210+nine_rand()%430);
    }
    nine_idle(10000,true);
    advance(720);
    for(unsigned n=0;n<24;++n) for(unsigned p=0;p<3;++p)
        assert(callbacks[n][p].calls==(unsigned)queued[n][p]);
    assert(nf.lost && nf.delayed && nf.dup && nf.cut_drops && nf.transitions>=5);
}
static struct {uint32_t id; uint8_t dst,b[36];} held_hint[10];
static bool nine_hold_hint(will_wcp_t *net,const will_wcp_message_t *msg,void *ctx) {
    (void)ctx; unsigned src=will_wcp_local_id(net);
    if (msg->length!=32 || msg->peer!=8) return false;
    memcpy(held_hint[src].b,msg->data,32);
    will_wcp_write_le(held_hint[src].b+32,will_wcp_read_le(msg->data+8,4)+1,4);
    held_hint[src].id=msg->transaction;held_hint[src].dst=msg->peer; return true;
}
/* Normal traffic model, no injected losses or partitions. One shared
 * synthetic 6 Mbit/s channel (send_frame serial_model), nine real service
 * instances and roster. Each measured request starts at the prior holder
 * and visits every node in turn; monitor checks ownership at each event. */
static void nine_receipt_rotating(bool enabled) {
    enum { N=72 };
    nine_no_timeslots=true;
    serial_model=true;
    nine_init(false);
    for(unsigned i=1;i<=size;++i){
        assert(will_mem_peer_receipt_wake(nodes[i].memory,true));
        assert(will_mem_peer_receipt_proof(nodes[i].memory,enabled));
        assert(will_wcp_set_peer_fairness(nodes[i].wcp,true));
        memset(&nine_bidi_trace[i],0,sizeof(nine_bidi_trace[i]));
        assert(will_wcp_trace_attach(nodes[i].wcp,&nine_bidi_trace[i]));
    }
    nine_obj(0,2);nine_idle(3000,true);
    uint64_t base_air=air_frames,base_busy=air_busy,base_start=now,base_lease=air_types[WILL_WCP_PAGE_LEASE],
        base_taken=air_types[WILL_WCP_P2P_TAKEN],checks=nf.snapshots,pubs=nf.transitions;
    uint64_t lat[N],sum=0,proofs=0,waits=0,wakes=0,rs=0,rl=0,retries=0,tx=0;
    unsigned peak=0,owner=2;
    for(unsigned t=0;t<N;++t){
        unsigned dst=owner%9+1;
        wdsm_result_t r={0};
        uint64_t start=now;
        nine_request(dst,0,5000,&r);
        for(unsigned i=0;i<5000&&!r.calls;++i)advance(1);
        assert(r.calls==1 && r.status==WILL_OK && watch[0].holder==dst);
        lat[t]=now-start;sum+=lat[t];owner=dst;
        advance(20);assert(r.calls==1);
        for(unsigned i=1;i<=size;++i){
            will_wdsm_peer_stats_t st;
            assert(will_wdsm_peer_stats(nodes[i].memory,&st)&&
                   st.receipt_occupied+st.receipt_staged<=6);
            if(st.receipt_occupied>peak)peak=st.receipt_occupied;
        }
    }
    const uint64_t wall=now-base_start;
    const uint64_t frames=air_frames-base_air,busy=air_busy-base_busy,
        leases=air_types[WILL_WCP_PAGE_LEASE]-base_lease,
        taken=air_types[WILL_WCP_P2P_TAKEN]-base_taken;
    nine_idle(3500,true);
    assert(nf.transitions-pubs==N);
    for(unsigned i=1;i<=size;++i){
        will_wdsm_peer_stats_t st;will_wcp_stats_t w;
        assert(will_wdsm_peer_stats(nodes[i].memory,&st));
        will_wcp_stats(nodes[i].wcp,&w);
        proofs+=st.receipt_reacquire_proofs;waits+=st.receipt_waits;wakes+=st.receipt_wakes;
        rs+=nine_bidi_trace[i].retry_deadline_single;rl+=nine_bidi_trace[i].retry_deadline_multi;
        retries+=w.retries;tx+=w.tx_frames;
    }
    for(unsigned i=1;i<N;++i){
        uint64_t x=lat[i];unsigned j=i;
        while(j&&lat[j-1]>x){lat[j]=lat[j-1];--j;}lat[j]=x;
    }
    if(enabled)assert(proofs>=N-9 && !waits && peak<=2);
    else assert(!proofs && waits && peak==6);
    printf("nine_receipt_rotating enabled=%u moves=%u mean_ms=%.3f p50_ms=%llu p95_ms=%llu max_ms=%llu model_wall_ms=%llu air_frames=%llu air_busy_ms=%llu beacon_frames=%llu taken_frames=%llu proofs=%llu receipt_waits=%llu wakes=%llu peak=%u check_events=%u publications=%u trace_rto1=%llu trace_rtomulti=%llu lifetime_wcp_retry=%llu lifetime_wcp_tx=%llu\n",
           enabled,N,(double)sum/N,(unsigned long long)lat[(N+1)/2-1],(unsigned long long)lat[(95*N+99)/100-1],
           (unsigned long long)lat[N-1],(unsigned long long)wall,(unsigned long long)frames,(unsigned long long)busy,
           (unsigned long long)leases,(unsigned long long)taken,(unsigned long long)proofs,(unsigned long long)waits,
           (unsigned long long)wakes,peak,(unsigned)(nf.snapshots-checks),(unsigned)(nf.transitions-pubs),
           (unsigned long long)rs,(unsigned long long)rl,(unsigned long long)retries,(unsigned long long)tx);
}
static void test_peer_nine(const char *mode,uint32_t seed) {
    if(!strcmp(mode,"receipt_rotating_off")||!strcmp(mode,"receipt_rotating_on")){
        nine_receipt_rotating(!strcmp(mode,"receipt_rotating_on"));return;
    }
    if (!strncmp(mode,"qos_candidate_",14)) {
        nine_candidate=nine_bidi_candidate=nine_qos_candidate=true;
        mode+=14;
    } else if (!strncmp(mode,"bidi_candidate_",15)) {
        nine_candidate=nine_bidi_candidate=true;
        mode+=15;
    } else if (!strncmp(mode,"candidate_",10)) {
        nine_candidate=true;
        mode+=10;
    }
    if(!strcmp(mode,"random")) { nine_random(seed); goto done; }
    if(!strncmp(mode,"traffic_",8)) nine_no_timeslots=true;
    bool q=!strcmp(mode,"quorum"); nine_init(q);
    if (!strcmp(mode,"idle_traffic") || !strncmp(mode,"traffic_",8)) {
        bool idle=!strcmp(mode,"idle_traffic") || !strcmp(mode,"traffic_idle");
        bool half=!strcmp(mode,"traffic_half"), loss=!strcmp(mode,"traffic_loss");
        wdsm_result_t results[20] = {0};
        if (!idle) nine_obj(0,2);
        nf.frames=nf.bytes=nf.hint_frames=0;
        memset(nf.type_frames,0,sizeof(nf.type_frames));
        memset(nf.type_bytes,0,sizeof(nf.type_bytes));
        if (loss) {nf.random=true; nf.rng=20261229;}
        for (unsigned i=0;i<20;++i) {
            if (!idle && (!half || i%4==0)) {
                unsigned dst=2+(i%8);
                if (dst==watch[0].holder) dst=dst%8+2;
                will_status_t st=will_mem_acquire(nodes[dst].memory,watch[0].ref,450,
                                                  wdsm_done,&results[i]);
                assert(st==WILL_OK || st==WILL_ERR_BUSY);
            }
            advance(500);
        }
        printf("nine %s duration_ms=10000 frames=%llu bytes=%llu lease_frames=%llu lease_bytes=%llu hint_frames=%llu\n", mode,
            (unsigned long long)nf.frames, (unsigned long long)nf.bytes,
            (unsigned long long)nf.type_frames[WILL_WCP_PAGE_LEASE],
            (unsigned long long)nf.type_bytes[WILL_WCP_PAGE_LEASE],
            (unsigned long long)nf.hint_frames);
        for (unsigned t=0;t<256;++t) if (nf.type_frames[t])
            printf("  type=%u frames=%llu bytes=%llu\n",t,
                (unsigned long long)nf.type_frames[t],(unsigned long long)nf.type_bytes[t]);
        assert(nf.frames && nf.type_frames[WILL_WCP_PAGE_LEASE]);
        goto done;
    }
    if(!strcmp(mode,"recovered")||!strcmp(mode,"contradiction"))nf.block_hintplane=true;
    if(!strcmp(mode,"recovered")||!strcmp(mode,"contradiction")||!strcmp(mode,"hints"))
        nf.block_taken_observers=true;
    nine_obj(0,2); nine_watch_t *w=watch; wdsm_result_t a={0},b={0};
    if(!strcmp(mode,"roster")||q) {
        /* Node 9 is both an independent allocator and voter. Absent ninth
         * member vetoes lifecycle even when an eight-member majority is up. */
        nine_obj(1,9); nine_request(9,0,1200,&a); advance(500); assert(a.calls==1&&a.status==WILL_OK&&w->holder==9);
        nine_partition(will_member_bit(9),true); advance(1400);
        wdsm_result_t f={0}; will_status_t rc=will_mem_free(nodes[9].memory,watch[1].ref,180,wdsm_done,&f);
        if(rc==WILL_OK){advance(300);assert(f.calls==1 && f.status!=WILL_OK);}
        assert(watch[1].holder==9);
        nine_idle(3000,true);
    } else if(!strcmp(mode,"before")) {
        nine_partition(will_member_bit(2),true); advance(1000);
        nine_request(9,0,350,&a); advance(450); assert(a.calls==1&&a.status==WILL_ERR_TIMEOUT&&w->holder==2);
        nine_idle(3500,true); nine_request(9,0,1200,&b); advance(300); assert(b.status==WILL_OK&&w->holder==9);
    } else if(!strcmp(mode,"frozen")||!strcmp(mode,"fragment")||!strcmp(mode,"publish")) {
        nf.type=WILL_WCP_P2P_TRANSFER; nf.src=2; nf.dst=9;
        nf.skip_last=strcmp(mode,"frozen")!=0;
        nine_request(9,0,1200,&a);
        will_wdsm_peer_stats_t s={0};
        for(unsigned n=0;n<1000&&!nf.forced;++n) advance(1);
        assert(nf.forced && will_wdsm_peer_stats(nodes[2].memory,&s)&&s.frozen==1&&!w->holder);
        w->forbid=will_member_bit(2);
        nine_partition(!strcmp(mode,"publish")?will_member_bit(1):will_member_bit(9),true);
        advance(1450); assert(a.calls==1 && a.status==WILL_ERR_TIMEOUT && !w->holder);
        nine_idle(5000,true); assert(w->holder==9&&a.calls==1);
    } else if(!strcmp(mode,"dual")||!strcmp(mode,"reboot")||!strcmp(mode,"recovered")) {
        nf.type=nf.capture_type=WILL_WCP_P2P_TAKEN; nf.src=9; nf.dst=2;
        nine_request(9,0,900,&a); advance(200);
        assert(a.calls==1&&a.status==WILL_OK&&w->holder==9&&nf.captured);
        w->forbid=will_member_bit(2); nine_partition(will_member_bit(2)|will_member_bit(9),true);
        advance(1300); assert(w->holder==9);
        if(!strcmp(mode,"reboot")) {
            nine_node(9,2,false); nine_heal(); nine_replay(); advance(2000);
            will_wdsm_peer_stats_t s; assert(!w->holder&&will_wdsm_peer_stats(nodes[2].memory,&s)&&s.frozen);
            nine_request(8,0,270,&b); advance(490); assert(b.calls==1&&b.status==WILL_ERR_TIMEOUT&&!w->holder);
        } else {
            if(!strcmp(mode,"recovered")) nine_node(2,2,false);
            nine_heal(); nine_replay(); nine_idle(5000,true); assert(w->holder==9);
            if(!strcmp(mode,"recovered")) {
                /* Home lost its RAM + forwarding record. Its old address is
                 * not permission to recreate the page. Probe real owners only. */
                nine_partition(will_member_bit(9),true); advance(1200);
                nine_request(2,0,450,&b); advance(550);
                assert(b.calls==1&&b.status==WILL_ERR_TIMEOUT&&w->holder==9);
                nf.capture_type=WILL_WCP_P2P_LOCATION; nf.captured=false; nf.cap_src=nf.cap_dst=0;
                nine_heal(); advance(1000);
                b=(wdsm_result_t){0}; nine_request(8,0,4000,&b); advance(3000);
                assert(nf.captured && b.calls==1&&b.status==WILL_OK&&w->holder==8);
                nine_replay(); advance(250); assert(w->holder==8);
            }
        }
    } else if(!strcmp(mode,"offline_bitmap")) {
        will_wdsm_peer_stats_t s;
        assert(will_wdsm_peer_stats(nodes[1].memory,&s) && (s.alive & 0x80));
        nine_partition(will_member_bit(9),true); advance(8000);
        assert(will_wdsm_peer_stats(nodes[1].memory,&s) && !(s.alive & 0x80));
        assert(w->holder==2);
        nine_heal(); advance(4000);
        assert(will_wdsm_peer_stats(nodes[1].memory,&s) && (s.alive & 0x80));
        assert(w->holder==2);
    } else if(!strcmp(mode,"chain")) {
        nf.type=WILL_WCP_P2P_TAKEN; nf.src=9; nf.dst=2; nine_request(9,0,900,&a); advance(220); assert(w->holder==9);
        nine_partition(will_member_bit(2),true); advance(1000);
        nine_request(8,0,2700,&b); advance(1900); assert(w->holder==8 && b.status==WILL_OK);
        nine_idle(4500,true); assert(w->holder==8);
    } else if(!strcmp(mode,"contention")) {
        nine_obj(1,3); wdsm_result_t c={0};
        nine_request(8,0,2300,&a); nine_request(9,0,2300,&b); nine_request(7,1,1900,&c);
        nine_idle(6000,true); advance(2400);
        assert(a.calls==1&&b.calls==1&&c.calls==1&&c.status==WILL_OK&&watch[1].holder==7);
        assert((w->holder==8||w->holder==9)&&nf.transitions>=3);
    } else if(!strcmp(mode,"bidi_pair")) {
        assert(nine_bidi_candidate);
        nine_obj(1,2);nine_obj(2,9);
        wdsm_result_t c={0};
        nine_request(9,0,2500,&a);nine_request(9,1,2500,&b);
        nine_request(2,2,2500,&c);
        nine_idle(6500,true);
        assert(a.calls==1&&b.calls==1&&c.calls==1&&a.status==WILL_OK&&
            b.status==WILL_OK&&c.status==WILL_OK&&watch[0].holder==9&&
            watch[1].holder==9&&watch[2].holder==2);
    } else if(!strcmp(mode,"contradiction")) {
        nine_request(9,0,900,&a); advance(250); assert(w->holder==9);
        nine_partition(will_member_bit(9),true); advance(900);
        for(unsigned i=6;i<=7;++i) {
            assert(will_wcp_register(nodes[i].wcp,WILL_WCP_P2P_LOCATE,NULL,NULL));
            assert(will_wcp_register(nodes[i].wcp,WILL_WCP_P2P_LOCATE,nine_hold_hint,NULL));
        }
        nine_request(8,0,9000,&b);
        for(unsigned i=0;i<7000 && (!held_hint[6].id || !held_hint[7].id);++i) advance(1);
        assert(held_hint[6].id && held_hint[6].id==held_hint[7].id);
        for(unsigned i=6;i<=7;++i) {
            const will_wcp_options_t opt={WILL_WCP_P0,true,held_hint[i].id};
            assert(will_wcp_send(nodes[i].wcp,8,WILL_WCP_P2P_LOCATION,held_hint[i].b,36,&opt,NULL,NULL,NULL)==WILL_WCP_OK);
        }
        advance(230); will_wdsm_peer_stats_t s;
        assert(will_wdsm_peer_stats(nodes[8].memory,&s)&&s.quarantined==1&&b.calls==1&&b.status==WILL_ERR_REJECTED);
        nine_heal(); advance(900); assert(w->holder==9);
        assert(will_mem_acquire(nodes[8].memory,w->ref,600,wdsm_done,&b)==WILL_ERR_REJECTED);
    } else if(!strcmp(mode,"hints")) {
        /* Suppress receipts initially: physical migration/callback does not
         * require a leader report or a refreshed checkpoint. */
        nf.type=WILL_WCP_HINT_SYNC; nine_request(9,0,1200,&a);advance(1200);
        assert(a.calls==1&&a.status==WILL_OK&&w->holder==9);
        will_wdsm_peer_stats_t l,cur,lag;
        assert(will_wdsm_peer_stats(nodes[1].memory,&l)&&will_wdsm_peer_stats(nodes[9].memory,&cur));
        assert(l.local_hint_digest==0&&cur.local_hint_digest!=0&&nf.forced);
        nf.type=WILL_WCP_HINT_SYNC;nf.src=2;nf.capture_type=WILL_WCP_HINT_SYNC;nf.cap_src=9;nf.cap_dst=1;
        advance(2800);
        assert(will_wdsm_peer_stats(nodes[1].memory,&l)&&l.hints_learned&&l.local_hint_digest==cur.local_hint_digest);
        uint32_t cp=l.hint_checkpoint;
        assert(nf.captured&&nf.cap_count==nf.cap_total);nf.type=nf.src=0;
        nine_partition(will_member_bit(8),true);
        nine_request(6,0,3000,&b);advance(2600);
        assert(b.calls==1&&b.status==WILL_OK&&w->holder==6);
        nine_replay(); /* previous transfer: cannot roll checkpoint back */
        nine_heal();
        for(unsigned n=0;n<14000;++n) {
            advance(1);
            if(n%50)continue;
            will_wdsm_peer_stats(nodes[1].memory,&l);will_wdsm_peer_stats(nodes[8].memory,&lag);
            if(l.hint_checkpoint>cp && lag.hints_match && lag.local_hint_digest==l.local_hint_digest)break;
        }
        assert(l.hint_checkpoint>cp && lag.hints_learned && lag.hints_match && lag.local_hint_digest==l.local_hint_digest);
        will_page_entry_t h;assert(will_gaddr_query(nodes[8].addresses,a.page,&h)==WILL_OK&&h.owner==6&&h.ownership==3);
        assert(will_gaddr_query(nodes[1].addresses,a.page,&h)==WILL_OK&&h.owner==6);
        /* Node 4 authenticated as itself is NOT either endpoint. A reported
         * higher serial cannot invent an observation or write the allocator. */
        uint8_t unproved[116]={1,0,1};uint8_t *key=unproved+80;
        const will_member_view_t *v=will_txn_view(nodes[1].txn);
        will_wcp_write_le(unproved+4,v->leader.term,4);will_wcp_write_le(unproved+8,v->epoch[1],8);
        key[0]=a.page;key[1]=2;key[2]=9;will_wcp_write_le(key+4,w->ref.generation,4);
        will_wcp_write_le(key+8,100,4);will_wcp_write_le(key+12,4096,2);
        will_wcp_write_le(key+16,v->epoch[2],8);will_wcp_write_le(key+24,v->epoch[9],8);
        will_wcp_write_le(key+32,991,4);const will_wcp_options_t opt={WILL_WCP_P1,true,992};
        assert(will_wcp_send(nodes[4].wcp,1,WILL_WCP_HINT_SYNC,unproved,sizeof(unproved),&opt,NULL,NULL,NULL)==WILL_WCP_OK);
        advance(130);will_wdsm_peer_stats(nodes[1].memory,&cur);
        assert(cur.hint_checkpoint==l.hint_checkpoint&&cur.local_hint_digest==l.local_hint_digest&&w->holder==6);
        wdsm_result_t c={0};nine_request(8,0,1200,&c);advance(450);assert(c.calls==1&&c.status==WILL_OK&&w->holder==8);
        will_wdsm_peer_stats(nodes[8].memory,&cur);assert(cur.redirects==lag.redirects);
        printf("hint exchange: frames=%llu wire_bytes=%llu leader_checkpoint=%u follower learned=%u (scheduled repairs + retries)\n",
               (unsigned long long)nf.hint_frames,(unsigned long long)nf.hint_air,l.hint_checkpoint,lag.hints_learned);
    } else if(!strcmp(mode,"digest")) {
        uint64_t rev0=0,sum0=0,rev1=0,sum1=0;
        assert(will_txn_directory_digest(nodes[1].txn,&rev0,&sum0));
        nine_request(9,0,900,&a);advance(600);assert(a.calls==1&&a.status==WILL_OK&&w->holder==9);
        assert(will_txn_directory_digest(nodes[1].txn,&rev1,&sum1)&&rev0==rev1&&sum0==sum1);
        /* Deterministic missing durable anchor on nonowner 8. Real heartbeat
         * comparison and the production VIEW request/diff/restore must fix it. */
        will_txn_t *follower=nodes[8].txn; follower->entries[a.page]=(will_resource_t){0};
        follower->digest_valid=false;
        assert(will_txn_directory_digest(follower,&rev1,&sum1)&&rev1<rev0&&sum1!=sum0);
        nf.capture_type=WILL_WCP_PAGE_LEASE;nf.cap_src=1;nf.cap_dst=8;
        advance(2100);will_wdsm_peer_stats_t s;
        assert(will_wdsm_peer_stats(nodes[8].memory,&s)&&s.directory_repairs>=1&&s.directory_matches);
        assert(will_txn_directory_digest(follower,&rev1,&sum1)&&rev1==rev0&&sum1==sum0);
        uint32_t seq=s.heartbeat_sequence;uint64_t ts=s.leader_diagnostic_ms;
        nine_replay();advance(45);assert(will_wdsm_peer_stats(nodes[8].memory,&s));
        assert(s.heartbeat_sequence>=seq&&s.leader_diagnostic_ms>=ts&&w->holder==9);
        /* Leader boot resets its timestamp/sequence namespace. Replay old
         * grant; it cannot revive stale lease or convert the home into owner. */
        nine_node(1,2,false);nine_replay();advance(2500);
        assert(will_txn_view(follower)->epoch[1]==2 && will_wdsm_peer_stats(nodes[8].memory,&s)&&
               s.online && s.directory_matches && w->holder==9);
        /* Newly booted leader reconstructs its optional hint checkpoint only
         * from surviving authenticated endpoints; ordinary RAM was never reissued. */
        will_wdsm_peer_stats_t ls,os;
        for(unsigned i=0;i<4000;++i) {
            will_wdsm_peer_stats(nodes[1].memory,&ls);will_wdsm_peer_stats(nodes[9].memory,&os);
            if(ls.local_hint_digest && ls.local_hint_digest==os.local_hint_digest)break;
            advance(1);
        }
        assert(ls.hints_learned && ls.local_hint_digest==os.local_hint_digest && w->holder==9);
        assert(nf.grant_frames && nf.grant_payload==nf.grant_frames*60);
        printf("digest: pings=%llu grants=%llu payload/grant=60 wire/grant=%.1f repairs=%u; simulated clocks intentionally skewed\n",
           (unsigned long long)nf.ping_frames,(unsigned long long)nf.grant_frames,
           (double)nf.grant_air/nf.grant_frames,s.directory_repairs);
    } else if(!strcmp(mode,"term")) {
        nf.capture_type=WILL_WCP_VIEW; nf.cap_src=1; nf.cap_dst=9;
        nine_partition(will_member_bit(9),true); advance(850); nine_heal(); advance(1400);
        assert(will_txn_request_directory_sync(nodes[9].txn)); advance(600);
        assert(nf.captured&&nf.cap_count==nf.cap_total);
        nf.type=WILL_WCP_P2P_TAKEN;nf.src=9;nf.dst=2;
        nine_request(9,0,1000,&a);advance(270);assert(w->holder==9);
        for(unsigned i=1;i<=size;++i)assert(will_txn_set_leader(nodes[i].txn,(will_leader_t){2,1}));
        nine_replay();nine_heal();nine_idle(5000,true);
        assert(w->holder==9&&will_txn_view(nodes[9].txn)->leader.term==2);
    } else if(!strcmp(mode,"lease")) {
        nine_obj(1,9); assert(will_mem_peer_lock(nodes[9].memory,watch[1].ref,true)==WILL_OK);
        watch[1].forbid=will_member_bit(9); nf.type=WILL_WCP_PAGE_LEASE; nf.src=1; nf.dst=9;
        advance(350); will_wdsm_peer_stats_t s; assert(will_wdsm_peer_stats(nodes[9].memory,&s)&&s.online);
        bool witnessed=false;
        for(unsigned i=0;i<1400;++i) {
            advance(1); will_wdsm_peer_stats(nodes[9].memory,&s);
            if(!s.online){ assert(clock_ms(&nodes[9])>=s.online_until); witnessed=true; break; }
        }
        assert(witnessed && will_mem_peer_lock(nodes[9].memory,watch[1].ref,false)==WILL_ERR_OFFLINE);
        nine_request(9,0,2200,&a); advance(250); assert(!a.calls&&w->holder==2);
        nine_heal(); advance(1300); assert(a.calls==1&&a.status==WILL_OK&&w->holder==9);
        watch[1].forbid=0; assert(will_mem_peer_lock(nodes[9].memory,watch[1].ref,false)==WILL_OK);
        nine_idle(3500,true);
    } else if(!strcmp(mode,"aba")) {
        nf.capture_type=WILL_WCP_P2P_TRANSFER; nine_request(9,0,1000,&a); advance(300); assert(w->holder==9&&nf.captured);
        will_mem_ref_t old=w->ref; assert(will_mem_free(nodes[9].memory,w->ref,2200,wdsm_done,&b)==WILL_OK);
        advance(1500); assert(b.calls==1&&b.status==WILL_OK&&!w->holder);
        w->active=false; nine_obj(0,2); assert(w->ref.address==old.address && w->ref.generation>old.generation);
        nine_replay(); advance(350); uint8_t x;
        for(unsigned i=1;i<=size;++i) assert(will_mem_read(nodes[i].memory,old,0,&x,1)!=WILL_OK);
        assert(w->holder==2); nine_idle(3500,true);
    } else assert(!"unknown nine-node scenario");
done:
    if (nine_candidate) {
        uint64_t interleave=0, overlaps=0, pressure=0, bundle=0, tail=0, items=0, fifo=0, reorder=0, defer=0;
        unsigned peak=0;
        uint64_t bidi_defers=0,single_fast=0,bulk_rto=0,qos_switch=0,qos_boost=0,qos_defer=0;
        for (unsigned i=1;i<=size;++i) {
            will_wcp_stats_t s; will_wdsm_peer_stats_t p;
            will_wcp_stats(nodes[i].wcp,&s);
            assert(will_mem_peer_fault_fifo_enabled(nodes[i].memory));
            assert(will_wdsm_peer_stats(nodes[i].memory,&p));
            interleave+=s.multifrag_interleaves; overlaps+=s.multifrag_overlap_starts;
            qos_switch+=s.qos_peer_switches;qos_boost+=s.qos_short_boosts;qos_defer+=s.qos_fresh_deferred;
            bidi_defers+=s.multifrag_bidi_defers; single_fast+=s.single_fast_admit;
            if(nine_bidi_candidate)bulk_rto+=nine_bidi_trace[i].retry_deadline_multi;
            pressure+=s.multifrag_pressure_events;
            if (peak<s.multifrag_peer_peak) peak=s.multifrag_peer_peak;
            bundle+=s.bundle_tx; tail+=s.bundle_tail_tx; items+=s.bundle_items_tx;
            fifo+=p.fifo_wait_turns; reorder+=p.fifo_wait_reordered; defer+=p.fifo_wait_deferred;
        }
        printf("nine candidate: capabilities=72 interleave=%llu overlap=%llu peer_peak=%u pressure=%llu bundle=%llu tail=%llu items=%llu fifo=%llu reorder=%llu defer=%llu\n",
          (unsigned long long)interleave,(unsigned long long)overlaps,peak,(unsigned long long)pressure,
          (unsigned long long)bundle,(unsigned long long)tail,(unsigned long long)items,
          (unsigned long long)fifo,(unsigned long long)reorder,(unsigned long long)defer);
        assert(fifo);
        if(nine_qos_candidate){
            printf("nine qos: switches=%llu boosts=%llu fresh_defer=%llu\n",
                (unsigned long long)qos_switch,(unsigned long long)qos_boost,(unsigned long long)qos_defer);
            if(!strcmp(mode,"random"))assert(qos_switch && qos_boost);
        }
        /* This seed actually overlaps two same-peer reassemblies and bundles
         * control on the production path; negotiated flags alone are not evidence. */
        if (!nine_bidi_candidate && !strcmp(mode,"random") && seed==1)
            assert(interleave && overlaps && peak>=2 && pressure && bundle && items);
        if(nine_bidi_candidate && !strcmp(mode,"bidi_pair"))
            assert(bidi_defers && single_fast && bundle && items);
        if(nine_bidi_candidate)
            printf("nine bidi: defers=%llu fast=%llu bulk_rto=%llu (surviving sessions)\n",
                (unsigned long long)bidi_defers,(unsigned long long)single_fast,
                (unsigned long long)bulk_rto);
    }
    printf("nine %s seed=%u cuts=%u blocked_frames=%u forced=%u lost=%u delayed=%u duplicates=%u checked_events=%u owner_publications=%u\n",
        mode,nf.seed,nf.cuts,nf.cut_drops,nf.forced,nf.lost,nf.delayed,nf.dup,nf.snapshots,nf.transitions);
    nf.active=false;
}
