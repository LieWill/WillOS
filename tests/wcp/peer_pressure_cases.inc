/* Shared single channel, 8 nodes, one hot 4 KiB flow and six cold
 * peers' periodic control and small P2 transfers. Fixed offered work and
 * deadlines; same channel model as serial_channel_cases, not physical PHY.
 * This is a diagnostic fixture, not a service-level latency assertion. */
enum { PEER_PRESSURE_HOT=48, PEER_PRESSURE_ROUNDS=12,
       PEER_PRESSURE_TOTAL=PEER_PRESSURE_HOT+6*PEER_PRESSURE_ROUNDS*2 };
typedef struct {
    uint16_t offset, bytes, budget;
    uint8_t peer, lane;
    unsigned attempts, busy, calls;
    uint64_t complete_ms;
    bool admitted, terminal;
    will_wcp_status_t status;
} peer_pressure_item_t;
static peer_pressure_item_t pp_items[PEER_PRESSURE_TOTAL];
static unsigned peer_adaptive_case;

static void pp_done(will_wcp_status_t rc, void *ctx) {
    peer_pressure_item_t *x = ctx;
    assert(!x->terminal && x->admitted && !x->calls);
    ++x->calls;
    x->terminal=true; x->status=rc; x->complete_ms=now;
}
static int pp_cmp(const void *a,const void *b) {
    const uint64_t l=*(const uint64_t*)a,r=*(const uint64_t*)b;
    return l<r?-1:l>r;
}
static uint64_t pp_p95(uint64_t *values,unsigned n) {
    if(!n) return 0;
    qsort(values,n,sizeof(*values),pp_cmp);
    return values[(n*95+99)/100-1];
}

static void test_peer_pressure(bool guarded) {
    size=8; master=1; serial_model=wide=true;
    for(unsigned i=1;i<=size;++i){
        will_wcp_config_t c=node_config(i,1,false);
        c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
        c.control_guard_ms=guarded&&i==1?20:0;
        nodes[i].wcp=will_wcp_create(&c);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,receive_sample,&nodes[i]));
        if(peer_adaptive_case==2){
            assert(will_wcp_set_multi_rto(nodes[i].wcp,true));
            assert(will_wcp_set_feedback_priority(nodes[i].wcp,true));
            assert(will_wcp_set_credit_wait(nodes[i].wcp,true));
        }
    }
    for(size_t i=0;i<sizeof(sample);++i)sample[i]=i*17u;
    advance(6000);
    unsigned n=0;
    for(unsigned i=0;i<PEER_PRESSURE_HOT;++i)
        pp_items[n++]=(peer_pressure_item_t){.offset=i*17,.bytes=4096,.budget=500,.peer=2,.lane=WILL_WCP_P2};
    for(unsigned i=0;i<PEER_PRESSURE_ROUNDS;++i)
        for(unsigned peer=3;peer<=size;++peer){
            pp_items[n++]=(peer_pressure_item_t){.offset=10+i*60,.bytes=32,.budget=120,.peer=peer,.lane=WILL_WCP_P0};
            pp_items[n++]=(peer_pressure_item_t){.offset=30+i*60,.bytes=256,.budget=220,.peer=peer,.lane=WILL_WCP_P2};
        }
    assert(n==PEER_PRESSURE_TOTAL);
    const uint64_t start=now;
    const uint64_t retries0=serial_retries();
    if(peer_adaptive_case)pressure_multi_drop=1;
    will_wcp_stats_t before, after;
    will_wcp_stats(nodes[1].wcp,&before);
    air_frames=air_bytes=air_busy=0;
    memset(air_types,0,sizeof air_types);
    memset(air_type_bytes,0,sizeof air_type_bytes);
    unsigned terminal=0, pending=0, peak=0;
    for(unsigned tick=0;tick<5000;++tick){
        for(unsigned turn=0;turn<n;++turn){
            peer_pressure_item_t *x=&pp_items[(tick+turn)%n];
            if(x->terminal||x->admitted||now-start<x->offset) continue;
            if(now-start>=x->offset+x->budget){
                x->status=WILL_WCP_TIMEOUT; x->terminal=true;x->complete_ms=now;
                continue;
            }
            will_wcp_options_t opts={.priority=x->lane,.reliable=true};
            ++x->attempts;
            uint64_t expiry=clock_ms(&nodes[1])+(start+x->offset+x->budget-now);
            will_wcp_status_t rc=will_wcp_send_prefixed_until(nodes[1].wcp,x->peer,
                WILL_WCP_ECHO,NULL,0,sample,x->bytes,&opts,expiry,pp_done,x,NULL);
            if(rc==WILL_WCP_OK)x->admitted=true;
            else if(rc==WILL_WCP_BUSY)++x->busy;
            else { x->status=rc;x->terminal=true;x->complete_ms=now; }
        }
        advance(1);
        terminal=pending=0;
        for(unsigned i=0;i<n;++i){
            terminal+=pp_items[i].terminal;
            pending+=pp_items[i].admitted&&!pp_items[i].terminal;
        }
        if(pending>peak)peak=pending;
        if(terminal==n)break;
    }
    const uint64_t done_ms=now-start;
    const uint64_t frames_done=air_frames;
    assert(terminal==n);
    if(peer_adaptive_case) assert(!pressure_multi_drop);
    for(unsigned i=0;i<200;++i){
        will_wcp_pressure_t p;
        assert(will_wcp_pressure_sample(nodes[1].wcp,&p));
        if(!count&&now>=air_until&&!p.control_queued&&!p.lane_depth[0]&&!p.lane_depth[1]&&!p.lane_depth[2])break;
        advance(1);
    }
    will_wcp_stats(nodes[1].wcp,&after);
    printf("peer_pressure,%s,offered=%u,done_ms=%llu,drain_ms=%llu,frames_done=%llu,frames_drain=%llu,retries=%llu,boosts=%llu,peak_pending=%u,lane0_wait=%llu,lane2_wait=%llu\n",
        guarded?"on":"off",n,(unsigned long long)done_ms,(unsigned long long)(now-start),
        (unsigned long long)frames_done,(unsigned long long)air_frames,
        (unsigned long long)(serial_retries()-retries0),
        (unsigned long long)(after.control_boosts-before.control_boosts),peak,
        (unsigned long long)(after.queue_wait_ms[0]-before.queue_wait_ms[0]),
        (unsigned long long)(after.queue_wait_ms[2]-before.queue_wait_ms[2]));
    double slow=1e99;
    unsigned completed_ok=0;
    for(unsigned peer=2;peer<=size;++peer){
        unsigned offered=0,attempts=0,busy=0,accepted=0,ok=0,miss=0,fail=0;
        uint64_t bytes=0,lat[PEER_PRESSURE_HOT],p0lat[PEER_PRESSURE_ROUNDS],
            p2lat[PEER_PRESSURE_HOT],max=0,end=0;
        unsigned p0n=0,p2n=0;
        for(unsigned i=0;i<n;++i){
            peer_pressure_item_t *x=&pp_items[i];
            if(x->peer!=peer)continue;
            ++offered;attempts+=x->attempts;busy+=x->busy;accepted+=x->admitted;
            const uint64_t age=x->complete_ms-(start+x->offset);
            assert(x->calls==(unsigned)x->admitted);
            miss+=age>x->budget||x->status==WILL_WCP_TIMEOUT;
            if(x->status!=WILL_WCP_OK){++fail;continue;}
            lat[ok++]=age;bytes+=x->bytes;if(age>max)max=age;
            if(x->lane==WILL_WCP_P0)p0lat[p0n++]=age;
            else p2lat[p2n++]=age;
            if(x->complete_ms-start>end)end=x->complete_ms-start;
        }
        uint64_t p95=pp_p95(lat,ok),p0p95=pp_p95(p0lat,p0n),p2p95=pp_p95(p2lat,p2n);
        /* Normalize rate by full workload duration, not by the shorter
         * window of an unusually lucky peer's successful transfers. */
        double goodput=bytes*1000.0/1024/done_ms;
        if(goodput<slow)slow=goodput;
        printf("peer_pressure_peer,%u,offered=%u,attempts=%u,busy=%u,accepted=%u,success=%u,fail=%u,deadline_miss=%u,received=%u,p95_ms=%llu,max_ms=%llu,p0_p95_ms=%llu,p2_p95_ms=%llu,last_ms=%llu,goodput_kib_s=%.3f\n",
            peer,offered,attempts,busy,accepted,ok,fail,miss,nodes[peer].received,
            (unsigned long long)p95,(unsigned long long)max,(unsigned long long)p0p95,
            (unsigned long long)p2p95,(unsigned long long)end,goodput);
        assert(ok+fail==offered && nodes[peer].received>=ok && nodes[peer].received<=accepted);
        completed_ok+=ok;
    }
    printf("peer_pressure_slowest_kib_s,%.3f\n",slow);
    if(peer_adaptive_case){
        printf("adaptive_peer_case,%u,success=%u,offered=%u,middle_loss=1\n",peer_adaptive_case,completed_ok,n);
        assert(completed_ok==n);
    }
    for(unsigned type=1;type<WILL_WCP_TYPE_COUNT;++type)
        if(air_types[type])
            printf("peer_pressure_type,%u,%llu,%llu\n",type,
                (unsigned long long)air_types[type],(unsigned long long)air_type_bytes[type]);
}
