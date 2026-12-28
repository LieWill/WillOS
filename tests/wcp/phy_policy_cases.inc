/* An explicit alternative to the PHY-neutral ideal channel model. Driver
 * submissions queue asynchronously per node, then a single rotating air
 * arbiter sends them. Completion is exactly once in this fake driver, not
 * an ESP-NOW guarantee. No loss, backoff, RSSI, PHY errors or Flash pauses.
 * Rates affect only ideal service time; reuse uses the production selection helper. */
#include "willos/net/profile.h"
enum { PHY_MODEL_MIXED, PHY_MODEL_FIXED6, PHY_MODEL_FIXED24, PHY_MODEL_LEASE,
       PHY_MODEL_PEER_FIXED };
enum { PHY_MODEL_HOT=48, PHY_MODEL_REVERSE=24, PHY_MODEL_ROUNDS=12,
       PHY_MODEL_JOBS=PHY_MODEL_HOT+PHY_MODEL_REVERSE+PHY_MODEL_ROUNDS*(1+6*2) };
typedef struct { uint8_t data[WILL_WCP_MAX_FRAME], dst, rate; uint16_t len; } phy_packet_t;
typedef struct {
    phy_packet_t q[4];
    unsigned head,count,pending;
    will_net_phy_t applied[9];
    uint64_t last_data[9], drain_start;
    uint64_t changes, drain_busy, drain_ms, window_busy, leased_bytes, frames, air_ms;
} phy_radio_t;
static phy_radio_t phy_radios[9];
static unsigned phy_model_policy, phy_air_owner, phy_air_cursor;
static phy_packet_t phy_air_packet;
static uint64_t phy_air_due, phy_air_frames, phy_air_bytes;
static bool phy_drop_middle;
static unsigned phy_isolated, phy_middle_drops, phy_isolated_drops, phy_lease_revokes;

/* Hypothetical static symmetric link policy: every link incident to node 8
 * is configured conservatively at 6 Mbps; all other peers use 24 Mbps. It
 * does not infer link quality from this ideal model. Both endpoints use the
 * same policy, and all lanes share the peer's fixed PHY. */
static will_wcp_espnow_phy_policy_t phy_policy_for_peer(unsigned src,unsigned dst) {
    if(phy_model_policy==PHY_MODEL_PEER_FIXED)
        return src==8||dst==8?WILL_ESPNOW_PHY_FIXED_CONTROL:WILL_ESPNOW_PHY_FIXED_DATA;
    return (will_wcp_espnow_phy_policy_t)phy_model_policy;
}

static will_wcp_status_t phy_model_send(void *ctx,const uint8_t mac[6],
    const uint8_t *data,size_t len){
    const node_t *node=ctx;
    phy_radio_t *r=&phy_radios[node->id];
    will_wcp_header_t h;
    size_t header_size;
    assert(will_wcp_inspect(data,len,&h,&header_size));
    assert(h.src==node->id&&h.dst==mac[5]&&len<=WILL_WCP_MAX_FRAME);
    bool ctrl=(h.flags&3)==WILL_WCP_P0;
    const will_net_profile_t profile={.control={WILL_NET_11G_6M,2},.data={WILL_NET_11G_24M,4}};
    bool positive=h.type==WILL_WCP_ACK||(h.type==WILL_WCP_WINDOW&&h.length==9&&
        header_size<=len&&len-header_size>=9&&will_wcp_read_le(data+header_size+1,8)!=0);
    uint64_t last=r->last_data[h.dst];
    bool fresh=ctrl&&positive&&last&&now>=last&&now-last<=8;
    will_net_phy_choice_t choice=will_net_phy_select(&profile,h.flags&3,
        phy_policy_for_peer(h.src,h.dst),r->applied[h.dst],fresh);
    assert(choice.plane.phy==WILL_NET_11G_6M||choice.plane.phy==WILL_NET_11G_24M);
    unsigned rate=choice.plane.phy==WILL_NET_11G_6M?6:24,window=choice.plane.window;
    bool change=r->applied[h.dst]!=choice.plane.phy;
    if(change&&r->pending){
        ++r->drain_busy;
        if(!r->drain_start)r->drain_start=now;
    }
    if(r->pending>=window)++r->window_busy;
    if((change&&r->pending)||r->pending>=window)return WILL_WCP_BUSY;
    if(change){++r->changes;r->applied[h.dst]=choice.plane.phy;}
    if(!ctrl&&choice.plane.phy==profile.data.phy)r->last_data[h.dst]=now;
    if(choice.reused){assert(ctrl&&positive&&window==2&&rate==24);r->leased_bytes+=len;}
    assert(r->count<4);
    phy_packet_t *p=&r->q[(r->head+r->count++)%4];
    p->dst=h.dst;p->rate=rate;p->len=len;memcpy(p->data,data,len);
    ++r->pending;
    return WILL_WCP_OK;
}
static bool phy_model_can_send(void *ctx){
    const node_t *node=ctx;
    return phy_radios[node->id].pending<4;
}

static void phy_model_tick(void){
    /* Keep production poll and retry clocks; only the transport is fake. */
    advance(1);
    if(phy_air_owner&&now>=phy_air_due){
        phy_radio_t *r=&phy_radios[phy_air_owner];assert(r->pending);
        if(!--r->pending&&r->drain_start){r->drain_ms+=now-r->drain_start;r->drain_start=0;}
        uint8_t src[6];mac(src,phy_air_owner);
        bool drop=phy_isolated&&(phy_air_owner==phy_isolated||phy_air_packet.dst==phy_isolated);
        if(drop)++phy_isolated_drops;
        if(phy_drop_middle){
            will_wcp_header_t header;size_t header_size;
            assert(will_wcp_inspect(phy_air_packet.data,phy_air_packet.len,&header,&header_size));
            if(header.type==WILL_WCP_ECHO&&header.count>1&&header.fragment==1){
                phy_drop_middle=false;drop=true;++phy_middle_drops;
            }
        }
        if(drop){
            /* Model aggregate MAC failure: no callback-to-ticket association.
             * Revoke all rate leases, retain WCP's end-to-end reliability. */
            memset(r->last_data,0,sizeof(r->last_data));++phy_lease_revokes;
        }
        phy_air_owner=0;
        if(!drop)will_wcp_receive(nodes[phy_air_packet.dst].wcp,src,phy_air_packet.data,phy_air_packet.len);
    }
    if(phy_air_owner)return;
    for(unsigned turn=0;turn<size;++turn){
        unsigned id=(phy_air_cursor+turn)%size+1;
        phy_radio_t *r=&phy_radios[id];
        if(!r->count)continue;
        phy_air_owner=id;phy_air_cursor=id%size;
        phy_air_packet=r->q[r->head];r->head=(r->head+1)%4;--r->count;
        /* Fixed 0.2ms frame allowance, ceil to the same 1ms model tick. */
        unsigned rate=phy_air_packet.rate,len=phy_air_packet.len;
        uint64_t ticks=(8*len+rate*200+rate*1000-1)/(rate*1000);
        assert(ticks);
        phy_air_due=now+ticks; ++r->frames;r->air_ms+=ticks;
        ++phy_air_frames;phy_air_bytes+=len;return;
    }
}
static bool phy_model_idle(void){
    if(phy_air_owner)return false;
    for(unsigned i=1;i<=size;++i){
        will_wcp_pressure_t p;
        assert(will_wcp_pressure_sample(nodes[i].wcp,&p));
        if(phy_radios[i].pending||p.control_queued||p.lane_depth[0]||p.lane_depth[1]||p.lane_depth[2])
            return false;
    }
    return true;
}
typedef struct {
    unsigned due,size,deadline,src,peer,lane,attempts,busy;
    uint64_t done;
    bool queued,finished;
    will_wcp_status_t result;
} phy_job_t;
static phy_job_t phy_jobs[PHY_MODEL_JOBS];
static void phy_job_done(will_wcp_status_t result,void *ctx){
    phy_job_t *j=ctx;assert(j->queued&&!j->finished);
    j->finished=true;j->result=result;j->done=now;
}
static int phy_cmp(const void *a,const void *b){
    uint64_t l=*(const uint64_t*)a,r=*(const uint64_t*)b;
    return l<r?-1:l>r;
}
static uint64_t phy_pct95(uint64_t *a,unsigned n){
    if(!n)return 0;
    qsort(a,n,sizeof(*a),phy_cmp);return a[(n*95+99)/100-1];
}
static void phy_fault_checks(const char *name) {
    /* Keep this stage after the performance counters are printed. */
    assert(phy_model_idle());
    unsigned revokes0=phy_lease_revokes,got=nodes[4].received;
    uint64_t retries=serial_retries(),begin=now;
    const will_wcp_options_t bulk={.priority=WILL_WCP_P2,.reliable=true};
    completion_t repair={0};
    phy_drop_middle=true;
    assert(will_wcp_send(nodes[1].wcp,4,WILL_WCP_ECHO,sample,4096,&bulk,done,&repair,NULL)==WILL_WCP_OK);
    for(unsigned i=0;i<3000&&!repair.calls;++i)phy_model_tick();
    assert(repair.calls==1&&repair.status==WILL_WCP_OK&&!phy_drop_middle);
    assert(phy_middle_drops==1&&phy_lease_revokes==revokes0+1);
    assert(serial_retries()>retries&&nodes[4].received==got+1);
    printf("phy_fault_middle,%s,elapsed_ms=%llu,retries=%llu,drops=%u,lease_revokes=%u,deliveries=%u,status=PASS\n",
        name,(unsigned long long)(now-begin),(unsigned long long)(serial_retries()-retries),
        phy_middle_drops,phy_lease_revokes-revokes0,nodes[4].received-got);
    for(unsigned i=0;i<1000&&!phy_model_idle();++i)phy_model_tick();
    assert(phy_model_idle()&&nodes[4].received==got+1);

    /* Missing link evidence must expire per ordinary heartbeat rule,
     * regardless of previous data-rate leases or MAC failure callbacks. */
    phy_isolated=8;
    will_wcp_node_status_t old,status;
    assert(will_wcp_node_status(nodes[1].wcp,8,&status)&&status.online);
    bool saw_offline=false;
    for(unsigned i=0;i<3300;++i){
        old=status;
        phy_model_tick();
        assert(will_wcp_node_status(nodes[1].wcp,8,&status));
        if(old.online&&!status.online){
            assert(clock_ms(&nodes[1])>=old.seen_ms+3000&&!status.clock_valid);
            saw_offline=true;
        }
    }
    assert(saw_offline&&!status.online&&phy_isolated_drops>0);
    assert(!phy_radios[1].last_data[8]);
    const will_wcp_options_t control={.priority=WILL_WCP_P0,.reliable=true};
    completion_t result={0};
    assert(will_wcp_send(nodes[1].wcp,8,WILL_WCP_ECHO,sample,32,&control,done,&result,NULL)==WILL_WCP_OFFLINE);
    assert(!result.calls);
    phy_isolated=0;
    for(unsigned i=0;i<4500;++i){
        phy_model_tick();
    }
    assert(will_wcp_node_status(nodes[1].wcp,8,&status)&&status.online&&status.epoch==1);
    assert(will_wcp_node_status(nodes[8].wcp,1,&status)&&status.online&&status.epoch==1);
    assert(!phy_radios[1].last_data[8]);
    got=nodes[8].received;begin=now;
    assert(will_wcp_send(nodes[1].wcp,8,WILL_WCP_ECHO,sample,32,&control,done,&result,NULL)==WILL_WCP_OK);
    for(unsigned i=0;i<3000&&!result.calls;++i)phy_model_tick();
    assert(result.calls==1&&result.status==WILL_WCP_OK&&nodes[8].received==got+1);
    printf("phy_fault_rejoin,%s,isolated_drops=%u,after_rejoin_p0_ms=%llu,status=PASS\n",
        name,phy_isolated_drops,(unsigned long long)(now-begin));
    for(unsigned i=0;i<1000&&!phy_model_idle();++i)phy_model_tick();
    assert(phy_model_idle()&&nodes[8].received==got+1);
}
static void test_phy_policy(unsigned policy){
    static const char *names[]={"mixed","fixed6","fixed24","feedback_lease8","peer_fixed"};
    assert(policy<=PHY_MODEL_PEER_FIXED);
    phy_model_policy=policy;size=8;master=1;serial_model=wide=true;
    for(unsigned i=1;i<=size;++i){
        will_wcp_config_t c=node_config(i,1,false);
        c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
        c.transport.send=phy_model_send;c.transport.can_send=phy_model_can_send;
        if(policy==PHY_MODEL_PEER_FIXED){
            /* Simulate configuring the peer before any driver submission.
             * No per-packet reconfiguration or bypass of global drain. */
            assert(!phy_radios[i].pending);
            const will_net_profile_t profile={.control={WILL_NET_11G_6M,2},.data={WILL_NET_11G_24M,4}};
            for(unsigned peer=1;peer<=size;++peer)
                if(peer!=i)
                    phy_radios[i].applied[peer]=will_net_phy_select(&profile,WILL_WCP_P0,
                        phy_policy_for_peer(i,peer),WILL_NET_DEFAULT,false).plane.phy;
        }
        nodes[i].wcp=will_wcp_create(&c);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,receive_sample,&nodes[i]));
    }
    for(unsigned i=0;i<sizeof(sample);++i)sample[i]=i*17u;
    for(unsigned i=0;i<6000;++i)phy_model_tick();
    for(unsigned i=0;i<1000&&!phy_model_idle();++i)phy_model_tick();
    assert(phy_model_idle());
    unsigned n=0;
    for(unsigned i=0;i<PHY_MODEL_HOT;++i)
        phy_jobs[n++]=(phy_job_t){.due=i*17,.size=4096,.deadline=500,.src=1,.peer=2,.lane=WILL_WCP_P2};
    /* Reverse hot transfers create actual same-peer outbound data followed
     * by positive feedback; otherwise a one-way workload cannot exercise
     * the candidate lease at all. */
    for(unsigned i=0;i<PHY_MODEL_REVERSE;++i)
        phy_jobs[n++]=(phy_job_t){.due=5+i*34,.size=4096,.deadline=500,.src=2,.peer=1,.lane=WILL_WCP_P2};
    for(unsigned i=0;i<PHY_MODEL_ROUNDS;++i){
        phy_jobs[n++]=(phy_job_t){.due=10+i*60,.size=32,.deadline=120,.src=1,.peer=2,.lane=WILL_WCP_P0};
        for(unsigned peer=3;peer<=size;++peer){
            phy_jobs[n++]=(phy_job_t){.due=10+i*60,.size=32,.deadline=120,.src=1,.peer=peer,.lane=WILL_WCP_P0};
            phy_jobs[n++]=(phy_job_t){.due=30+i*60,.size=256,.deadline=220,.src=1,.peer=peer,.lane=WILL_WCP_P2};
        }
    }
    assert(n==PHY_MODEL_JOBS);
    uint64_t start=now,retries0=serial_retries();
    phy_radio_t before[9];memcpy(before,phy_radios,sizeof before);
    uint64_t frames0=phy_air_frames,bytes0=phy_air_bytes;
    unsigned total=0;
    for(unsigned tick=0;tick<6000;++tick){
        for(unsigned turn=0;turn<n;++turn){
            phy_job_t *j=&phy_jobs[(tick+turn)%n];
            if(j->finished||j->queued||now-start<j->due)continue;
            if(now-start>=j->due+j->deadline){
                j->result=WILL_WCP_TIMEOUT;j->finished=true;j->done=now;continue;
            }
            ++j->attempts;
            will_wcp_options_t o={.priority=j->lane,.reliable=true};
            uint64_t expiry=clock_ms(&nodes[j->src])+start+j->due+j->deadline-now;
            will_wcp_status_t rc=will_wcp_send_prefixed_until(nodes[j->src].wcp,j->peer,
                WILL_WCP_ECHO,NULL,0,sample,j->size,&o,expiry,phy_job_done,j,NULL);
            if(rc==WILL_WCP_OK)j->queued=true;
            else if(rc==WILL_WCP_BUSY)++j->busy;
            else{j->result=rc;j->finished=true;j->done=now;}
        }
        phy_model_tick();total=0;
        for(unsigned i=0;i<n;++i)total+=phy_jobs[i].finished;
        if(total==n)break;
    }
    assert(total==n);
    uint64_t duration=now-start,complete_frames=phy_air_frames-frames0;
    for(unsigned i=0;i<1000&&!phy_model_idle();++i)phy_model_tick();
    assert(phy_model_idle());
    uint64_t changes=0,drains=0,drain_ms=0,windows=0,leased=0;
    for(unsigned i=1;i<=size;++i){
        phy_radio_t *r=&phy_radios[i],*b=&before[i];
        changes+=r->changes-b->changes;drains+=r->drain_busy-b->drain_busy;
        drain_ms+=r->drain_ms-b->drain_ms;windows+=r->window_busy-b->window_busy;
        leased+=r->leased_bytes-b->leased_bytes;
    }
    printf("phy_policy,%s,offered=%u,done_ms=%llu,drain_ms=%llu,frames_done=%llu,frames_drain=%llu,wire_bytes=%llu,retries=%llu,changes=%llu,drain_busy=%llu,drain_wait_sum_ms=%llu,window_busy=%llu,leased_wire_bytes=%llu\n",
        names[policy],n,(unsigned long long)duration,(unsigned long long)(now-start),
        (unsigned long long)complete_frames,(unsigned long long)(phy_air_frames-frames0),
        (unsigned long long)(phy_air_bytes-bytes0),(unsigned long long)(serial_retries()-retries0),
        (unsigned long long)changes,(unsigned long long)drains,(unsigned long long)drain_ms,
        (unsigned long long)windows,(unsigned long long)leased);
    double slow=1e99;
    for(unsigned peer=1;peer<=size;++peer){
        unsigned offered=0,ok=0,accepted=0,fail=0,miss=0,attempts=0,busy=0;
        uint64_t p0lat[PHY_MODEL_ROUNDS],p2lat[PHY_MODEL_HOT],max=0,bytes=0;
        unsigned p0n=0,p2n=0;
        for(unsigned i=0;i<n;++i){
            phy_job_t *j=&phy_jobs[i];if(j->peer!=peer)continue;
            ++offered;accepted+=j->queued;attempts+=j->attempts;busy+=j->busy;
            uint64_t age=j->done-start-j->due;
            miss+=(age>j->deadline||j->result==WILL_WCP_TIMEOUT);
            if(j->result!=WILL_WCP_OK){++fail;continue;}
            ++ok;bytes+=j->size;if(age>max)max=age;
            if(j->lane==WILL_WCP_P0)p0lat[p0n++]=age;else p2lat[p2n++]=age;
        }
        uint64_t p0p95=phy_pct95(p0lat,p0n),p2p95=phy_pct95(p2lat,p2n);
        double goodput=bytes*1000.0/1024/duration;if(goodput<slow)slow=goodput;
        printf("phy_policy_peer,%u,offered=%u,attempts=%u,busy=%u,accepted=%u,success=%u,fail=%u,deadline_miss=%u,received=%u,p0_p95_ms=%llu,p2_p95_ms=%llu,max_ms=%llu,goodput_kib_s=%.3f\n",
            peer,offered,attempts,busy,accepted,ok,fail,miss,nodes[peer].received,
            (unsigned long long)p0p95,(unsigned long long)p2p95,(unsigned long long)max,goodput);
        assert(ok+fail==offered&&nodes[peer].received>=ok&&nodes[peer].received<=accepted);
    }
    printf("phy_policy_slowest_kib_s,%.3f\n",slow);
    if(policy==PHY_MODEL_LEASE)assert(leased>0);
    else assert(!leased);
    if(policy==PHY_MODEL_PEER_FIXED)assert(!changes&&!drains&&!drain_ms);
    phy_fault_checks(names[policy]);
}
