/* Real WCP endpoints and existing serial-channel simulator. This tests
 * negotiated transport concurrency and its fault boundaries, not RF speed. */
static uint8_t mp_data[3][WILL_WCP_MAX_MESSAGE];
static size_t mp_length[3];
static unsigned mp_delivered[3], mp_tx[3][64], mp_seq[3];
static completion_t mp_c[3];
static bool mp_bundle_test;
static bool mp_hold_tail[3], mp_loss, mp_reorder, mp_duplicate, mp_ack_loss,
            mp_cancel_loss, mp_gate_third;
static unsigned mp_lost, mp_ack_lost, mp_cancel_lost;
static bool mp_burst_order, mp_short_gate, mp_short_sent, mp_hold_overlap,
            mp_duplicate_zero, mp_zero_duplicated;
static unsigned mp_delay_last[3];
static packet_t mp_old;
static bool qos_capture;
static bool narrow_observe,narrow_active;
static unsigned narrow_on,narrow_off;
static bool narrow_hook(void *ctx,bool ready){
    if(((node_t *)ctx)->id==1 && narrow_active!=ready){
        narrow_active=ready;
        if(ready)++narrow_on;else ++narrow_off;
    }
    return true;
}
static unsigned qos_items[128],qos_count;

static bool mp_receive(will_wcp_t *w, const will_wcp_message_t *msg, void *ctx) {
    (void)w; (void)ctx;
    assert(msg->transaction >= 100 && msg->transaction < 103);
    unsigned m = msg->transaction - 100;
    assert(msg->length == mp_length[m]);
    assert(!memcmp(msg->data,mp_data[m],msg->length));
    assert(mp_delivered[m]++ == 0);
    return true;
}

static will_wcp_status_t mp_send(void *ctx,const uint8_t mac_[6],
    const uint8_t *data,size_t length) {
    will_wcp_header_t h;
    size_t header;
    assert(will_wcp_inspect(data,length,&h,&header));
    unsigned before=count;
    will_wcp_status_t result=send_frame(ctx,mac_,data,length);
    if (result!=WILL_WCP_OK) return result;
    if(qos_capture && h.src==1 &&
       (h.type==WILL_WCP_ECHO || h.type==WILL_WCP_SYNC_OP) &&
       qos_count<sizeof(qos_items)/sizeof(qos_items[0]))
        qos_items[qos_count++]=h.transaction;
    if (h.type==WILL_WCP_ECHO && h.count>1) {
        assert(h.transaction>=100 && h.transaction<103);
        unsigned m=h.transaction-100;
        if (mp_gate_third && m==2) assert(mp_c[0].calls || mp_c[1].calls);
        if (mp_burst_order && m==1)
            assert(mp_tx[0][0] && mp_tx[0][1] && mp_tx[0][2]);
        if (mp_short_gate && m==1) assert(mp_short_sent);
        if (mp_hold_overlap && m==2) assert(mp_c[1].calls);
        ++mp_tx[m][h.fragment];
        if (!h.fragment) {
            assert(!mp_seq[m] || mp_seq[m]==h.sequence);
            mp_seq[m]=h.sequence;
            if (m==0 && !mp_old.length && count>before) mp_old=packets[before];
        }
        if ((mp_hold_tail[m] && h.fragment+1==h.count) ||
            (m==0 && h.fragment==1 && mp_loss)) {
            count=before;
            if (m==0 && h.fragment==1 && mp_loss) {
                mp_loss=false; ++mp_lost;
            }
            return result;
        }
        if (h.fragment+1==h.count && mp_delay_last[m]) {
            for (unsigned i=before;i<count;++i) packets[i].due+=mp_delay_last[m];
            mp_delay_last[m]=0;
        }
        if (m==1 && !h.fragment && mp_reorder) {
            for (unsigned i=before;i<count;++i) packets[i].due+=13;
            mp_reorder=false;
        }
        if (m==1 && h.fragment==1 && mp_duplicate && count>before) {
            assert(count<sizeof(packets)/sizeof(packets[0]));
            packet_t copy=packets[before];copy.due+=6;
            packets[count++]=copy;mp_duplicate=false;
        }
    } else if (h.type==WILL_WCP_ECHO && h.count==1 && h.transaction==102) {
        mp_short_sent=true;
    } else if (h.type==WILL_WCP_WINDOW && h.dst==3 && h.length==9 &&
        !will_wcp_read_le(data+header+1,8) && mp_duplicate_zero && count>before) {
        assert(count+1<sizeof(packets)/sizeof(packets[0]));
        packet_t copy=packets[before];copy.due+=1;
        packets[count++]=copy;
        mp_duplicate_zero=false;
        mp_zero_duplicated=true;
    } else if (h.type==WILL_WCP_ACK && h.src==2 && mp_ack_loss) {
        count=before;mp_ack_loss=false;++mp_ack_lost;
    } else if (h.type==WILL_WCP_CANCEL && h.src==1 && mp_cancel_loss) {
        count=before;mp_cancel_loss=false;++mp_cancel_lost;
    }
    return result;
}

static void mp_node(unsigned id,uint64_t epoch,bool cap) {
    will_wcp_config_t c=node_config(id,epoch,false);
    c.multi_fragment=cap;
    if(mp_bundle_test)c.control_bundle=true;
    c.retry_ms=80; /* deterministic loss case avoids RF RTT assumptions */
    c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
    c.transport.send=mp_send;
    if(narrow_observe){c.credit_wait=true;c.transport.set_data_headroom=narrow_hook;}
    nodes[id].wcp=will_wcp_create(&c);
    assert(nodes[id].wcp && will_wcp_start(nodes[id].wcp)==WILL_WCP_OK);
    assert(will_wcp_register(nodes[id].wcp,WILL_WCP_ECHO,mp_receive,&nodes[id]));
}

static void mp_start(unsigned total,bool receiver) {
    size=total;wide=serial_model=true;master=1;
    for (unsigned id=1;id<=size;++id) mp_node(id,1,id!=2 || receiver);
    for (unsigned i=0;i<3;++i) {
        mp_length[i]=4096;
        for (size_t j=0;j<sizeof(mp_data[i]);++j)
            mp_data[i][j]=(uint8_t)(i*101+j*17+(j>>7));
    }
    advance(1800);
    assert(will_wcp_peer_multifrag(nodes[1].wcp,2)==receiver);
    assert(will_wcp_peer_multifrag(nodes[2].wcp,1)==receiver);
}

static void mp_queue(unsigned m,unsigned sender,will_wcp_priority_t priority,uint32_t *ticket) {
    will_wcp_options_t opt={.priority=priority,.reliable=true,.transaction=100+m};
    assert(will_wcp_send(nodes[sender].wcp,2,WILL_WCP_ECHO,mp_data[m],
        mp_length[m],&opt,done,&mp_c[m],ticket)==WILL_WCP_OK);
}

static void mp_wait(unsigned n) {
    for (unsigned i=0;i<2000;++i) {
        unsigned complete=0;
        for (unsigned m=0;m<n;++m) complete+=mp_c[m].calls;
        if (complete==n) return;
        advance(1);
    }
    assert(false);
}
static void mp_stats(bool two) {
    will_wcp_stats_t tx,rx;
    will_wcp_stats(nodes[1].wcp,&tx);
    will_wcp_stats(nodes[2].wcp,&rx);
    assert(rx.reassembly_used==0 && rx.reassembly_peak<=2);
    if(two) {
        assert(tx.multifrag_interleaves && rx.multifrag_peer_peak==2);
    } else {
        assert(!tx.multifrag_interleaves && rx.reassembly_peak==1);
    }
    printf("multi_fragment,interleaves=%llu,peer_peak=%u,frames=%llu,retries=%llu,rx_peak=%u\n",
        (unsigned long long)tx.multifrag_interleaves,rx.multifrag_peer_peak,
        (unsigned long long)tx.tx_frames,(unsigned long long)tx.fragment_retries,rx.reassembly_peak);
}
static void test_qos(bool enabled,bool mixed){
    mp_start(3,true);
    assert(will_wcp_set_peer_fairness(nodes[1].wcp,enabled));
    qos_capture=true;
    mp_loss=true; /* one real missing fragment, verify exact callbacks */
    if(mixed){
        mp_length[2]=24;
        assert(will_wcp_register(nodes[3].wcp,WILL_WCP_SYNC_OP,mp_receive,&nodes[3]));
    }
    mp_queue(0,1,WILL_WCP_P1,NULL);
    mp_queue(1,1,WILL_WCP_P1,NULL);
    will_wcp_options_t o={.priority=mixed?WILL_WCP_P0:WILL_WCP_P1,
                         .reliable=true,.transaction=102};
    assert(will_wcp_send(nodes[1].wcp,3,mixed?WILL_WCP_SYNC_OP:WILL_WCP_ECHO,
                         mp_data[2],mp_length[2],&o,done,&mp_c[2],NULL)==WILL_WCP_OK);
    if(mixed)air_until=now+10; /* queued P0 becomes old, not ACK-waiting */
    mp_wait(3);
    for(unsigned i=0;i<3;++i)
        assert(mp_c[i].calls==1 && mp_c[i].status==WILL_WCP_OK && mp_delivered[i]==1);
    assert(mp_lost==1 && qos_count>=3);
    will_wcp_stats_t st;will_wcp_stats(nodes[1].wcp,&st);
    if(enabled){
        if(mixed)assert(st.qos_short_boosts && qos_items[0]==102);
        else assert(qos_items[0]==100 && qos_items[1]==102 && st.qos_peer_switches);
    }else assert(!st.qos_short_boosts && !st.qos_peer_switches && !st.qos_fresh_deferred);
    printf("qos enabled=%u mixed=%u first=%u,%u,%u switches=%llu boosts=%llu deferred=%llu retries=%llu\n",
       enabled,mixed,qos_items[0],qos_items[1],qos_items[2],
       (unsigned long long)st.qos_peer_switches,(unsigned long long)st.qos_short_boosts,
       (unsigned long long)st.qos_fresh_deferred,(unsigned long long)st.retries);
}
static void test_narrow(const char *mode){
    narrow_observe=true;mp_start(3,true);
    bool old=!strcmp(mode,"legacy");
    unsigned type=!strcmp(mode,"sync_op")?WILL_WCP_SYNC_OP:
        !strcmp(mode,"sync_result")?WILL_WCP_SYNC_RESULT:
        !strcmp(mode,"taken")?WILL_WCP_P2P_TAKEN:WILL_WCP_P2P_ACQUIRE;
    bool feedback=!strcmp(mode,"feedback");
    unsigned src=feedback?2:1,dst=feedback?1:2;
    assert(will_wcp_set_data_headroom(nodes[1].wcp,true));
    assert(will_wcp_set_headroom_business_only(nodes[1].wcp,!old));
    mp_length[0]=24;
    if(feedback)type=WILL_WCP_ECHO;
    else assert(will_wcp_register(nodes[dst].wcp,type,mp_receive,&nodes[dst]));
    will_wcp_options_t o={WILL_WCP_P0,true,100};
    assert(will_wcp_send(nodes[src].wcp,dst,type,mp_data[0],mp_length[0],&o,done,&mp_c[0],NULL)==WILL_WCP_OK);
    mp_wait(1);
    assert(mp_c[0].calls==1 && mp_c[0].status==WILL_WCP_OK && mp_delivered[0]==1);
    advance(5);
    bool should=old || type==WILL_WCP_SYNC_OP || type==WILL_WCP_SYNC_RESULT;
    assert(should ? narrow_on>0 && narrow_off==narrow_on : narrow_on==0);
    assert(!narrow_active);
    printf("headroom narrow %s on=%u off=%u completed=1\n",mode,narrow_on,narrow_off);
}
static void test_multi_fragment(const char *scenario) {
    if(!strncmp(scenario,"headroom_",9)){test_narrow(scenario+9);return;}

    if(!strncmp(scenario,"qos_",4)){
        test_qos(strstr(scenario,"_on")!=NULL,strstr(scenario,"mixed")!=NULL);return;
    }
    bool legacy=!strcmp(scenario,"legacy"), baseline=!strcmp(scenario,"baseline");
    bool fault=!strcmp(scenario,"fault"), cancel=!strcmp(scenario,"cancel");
    bool reboot=!strcmp(scenario,"reboot"), contention=!strcmp(scenario,"contention");
    mp_start(contention?3:2,!legacy);
    if (baseline) {
        assert(will_wcp_set_multi_fragment(nodes[1].wcp,false));
        assert(will_wcp_set_multi_fragment(nodes[2].wcp,false));
    }
    if (fault) {
        mp_loss=mp_reorder=mp_duplicate=mp_ack_loss=true;
        /* Six fragments each also exercise the aggregate six-credit window. */
        mp_length[0]=mp_length[1]=8192;
    }
    if (cancel || reboot) mp_hold_tail[0]=mp_hold_tail[1]=true;
    uint32_t first_ticket;
    mp_queue(0,1,WILL_WCP_P1,&first_ticket);
    mp_queue(1,1,cancel?WILL_WCP_P2:WILL_WCP_P1,NULL);
    if (!legacy && !baseline) assert(!will_wcp_set_multi_fragment(nodes[1].wcp,false));
    if (cancel || reboot) {
        will_wcp_stats_t rx;
        for(unsigned i=0;i<120;++i) {
            advance(1);will_wcp_stats(nodes[2].wcp,&rx);
            if(rx.reassembly_used==2) break;
        }
        assert(rx.reassembly_used==2 && mp_old.length && !mp_delivered[0] && !mp_delivered[1]);
        if (cancel) {
            mp_cancel_loss=true;
            assert(will_wcp_cancel(nodes[1].wcp,first_ticket));
            assert(mp_c[0].calls==1 && mp_c[0].status==WILL_WCP_CANCELLED);
            mp_hold_tail[1]=false;
            mp_queue(2,1,WILL_WCP_P1,NULL);
            mp_wait(3);advance(150);
            assert(mp_cancel_lost==1 && !mp_delivered[0]);
            assert(mp_delivered[1]==1 && mp_delivered[2]==1);
            assert(mp_c[1].status==WILL_WCP_OK && mp_c[2].status==WILL_WCP_OK);
            uint8_t address[6];mac(address,1);
            will_wcp_receive(nodes[2].wcp,address,mp_old.data,mp_old.length);
            advance(200);
            assert(!mp_delivered[0]);
            mp_stats(true);
        } else {
            will_wcp_destroy(nodes[2].wcp);nodes[2].wcp=NULL;
            mp_node(2,2,true);
            advance(2000);
            assert(mp_c[0].calls==1 && mp_c[0].status==WILL_WCP_OFFLINE);
            assert(mp_c[1].calls==1 && mp_c[1].status==WILL_WCP_OFFLINE);
            assert(!mp_delivered[0] && !mp_delivered[1] &&
                   will_wcp_peer_multifrag(nodes[1].wcp,2));
            uint8_t address[6];mac(address,1);
            will_wcp_receive(nodes[2].wcp,address,mp_old.data,mp_old.length);
            mp_queue(2,1,WILL_WCP_P1,NULL);
            mp_wait(3);advance(150);
            assert(mp_delivered[2]==1 && mp_c[2].status==WILL_WCP_OK &&
                   !mp_delivered[0] && !mp_delivered[1]);
        }
        return;
    }
    mp_gate_third=!contention;
    mp_queue(2,contention?3:1,WILL_WCP_P1,NULL);
    mp_wait(3);advance(200);
    for (unsigned i=0;i<3;++i)
        assert(mp_delivered[i]==1 && mp_c[i].calls==1 && mp_c[i].status==WILL_WCP_OK);
    if (fault) assert(mp_lost==1 && mp_ack_lost==1 && mp_tx[0][1]>=2 &&
                      !mp_reorder && !mp_duplicate);
    mp_stats(!legacy && !baseline);
    if (!legacy) assert(will_wcp_set_multi_fragment(nodes[1].wcp,false));
}

/* Paced/adaptive policy tests use the exact same negotiated endpoints and
 * existing simulated serial medium as the original interleave tests. */
static void mp_policy(will_wcp_multifrag_policy_t policy) {
    for(unsigned i=1;i<=size;++i)
        assert(will_wcp_set_multifrag_policy(nodes[i].wcp,policy));
}
static void mp_all_ok(unsigned n) {
    for(unsigned i=0;i<n;++i)
        assert(mp_c[i].calls==1 && mp_c[i].status==WILL_WCP_OK &&
               mp_delivered[i]==1);
}
static void mp_reset_counts(void) {
    memset(mp_c,0,sizeof mp_c);
    memset(mp_delivered,0,sizeof mp_delivered);
    memset(mp_tx,0,sizeof mp_tx);
    memset(mp_seq,0,sizeof mp_seq);
}
static void test_multifrag_paced(const char *scenario) {
    bool adaptive=strcmp(scenario,"burst")!=0;
    bool loss=!strcmp(scenario,"loss"), window=!strcmp(scenario,"window");
    mp_start(window?3:2,true);
    mp_policy(adaptive?WILL_WCP_MULTIFRAG_ADAPTIVE:WILL_WCP_MULTIFRAG_BURST);
    assert(!will_wcp_set_multifrag_policy(nodes[1].wcp,(will_wcp_multifrag_policy_t)99));
    uint64_t start=now;
    will_wcp_stats_t tx,rx;
    if (loss) {
        /* Actual fast gap repair must lower admission to one, without
         * preventing the already admitted ticket from completing. */
        mp_loss=true;
        mp_queue(0,1,WILL_WCP_P1,NULL);
        assert(!will_wcp_set_multifrag_policy(nodes[1].wcp,WILL_WCP_MULTIFRAG_BURST));
        mp_wait(1);advance(30);
        mp_all_ok(1);
        assert(mp_lost==1 && will_wcp_multifrag_backoff(nodes[1].wcp,2)==2);
        will_wcp_stats(nodes[1].wcp,&tx);
        assert(tx.multifrag_pressure_events && !tx.multifrag_overlap_starts);
        /* While backoff applies, second ticket cannot be emitted before
         * the first has completed. Both clean completions restore overlap.
         * Delaying a tail keeps an actual overlap opportunity open. */
        mp_delay_last[1]=20;
        mp_hold_overlap=true;
        mp_queue(1,1,WILL_WCP_P1,NULL);
        mp_queue(2,1,WILL_WCP_P1,NULL);
        mp_wait(3);advance(30);mp_all_ok(3);
        assert(!will_wcp_multifrag_backoff(nodes[1].wcp,2));
        will_wcp_stats(nodes[1].wcp,&tx);
        assert(!tx.multifrag_overlap_starts);
        mp_reset_counts();mp_hold_overlap=false;
    }
    mp_burst_order=true;
    /* Delay page0's final fragment (not loss) so page1 can arrive while
     * its independent assembly is still live. Its sender has already
     * submitted the entire first burst before starting page1. */
    mp_delay_last[0]=window?35:13;
    if(window) mp_delay_last[1]=35;
    mp_queue(0,1,WILL_WCP_P1,NULL);
    mp_queue(1,1,WILL_WCP_P1,NULL);
    if (window) {
        for(unsigned i=0;i<100;++i) {
            advance(1);will_wcp_stats(nodes[2].wcp,&rx);
            if(rx.reassembly_used==2)break;
        }
        assert(rx.reassembly_used==2);
        mp_duplicate_zero=true;
        mp_queue(2,3,WILL_WCP_P1,NULL);
        for(unsigned i=0;i<30;++i) {
            advance(1);
            if(mp_zero_duplicated && will_wcp_multifrag_backoff(nodes[3].wcp,2))break;
        }
        assert(mp_zero_duplicated);
        advance(4);will_wcp_stats(nodes[3].wcp,&tx);
        assert(tx.busy_windows && tx.multifrag_pressure_events==1 &&
               will_wcp_multifrag_backoff(nodes[3].wcp,2)==2);
    } else {
        /* Real short P0 must be eligible throughout the page burst. */
        mp_length[2]=4;
        mp_short_gate=adaptive;
        mp_queue(2,1,WILL_WCP_P0,NULL);
    }
    mp_wait(3);advance(100);mp_all_ok(3);
    will_wcp_stats(nodes[1].wcp,&tx);
    will_wcp_stats(nodes[2].wcp,&rx);
    assert(tx.multifrag_overlap_starts && rx.multifrag_peer_peak==2 &&
           !rx.reassembly_used && rx.reassembly_peak==2);
    if(!window)assert(mp_short_sent);
    printf("paced,%s,elapsed_ms=%llu,overlap=%llu,pressure=%llu,peer_peak=%u,retries=%llu\n",
        scenario,(unsigned long long)(now-start),
        (unsigned long long)tx.multifrag_overlap_starts,
        (unsigned long long)tx.multifrag_pressure_events,rx.multifrag_peer_peak,
        (unsigned long long)tx.fragment_retries);
    /* Mode can change only after the outstanding fragment tickets drain. */
    mp_policy(WILL_WCP_MULTIFRAG_INTERLEAVE);
    assert(!will_wcp_multifrag_backoff(nodes[1].wcp,2));
}

/* Real bidirectional on-wire overlap: hold a remote final fragment so
 * this sender has an actual incoming partial reassembly while two
 * outbound tickets are ready. No production timers or fake pressure. */
static completion_t bi_done[3];
static unsigned bi_rx[3];
static uint8_t bi_data[3][4096];
static bool bi_delay, bi_guard;
static will_wcp_status_t bi_send(void *ctx, const uint8_t mac_[6],
                                const uint8_t *data,size_t length) {
    will_wcp_header_t h; size_t head;
    assert(will_wcp_inspect(data,length,&h,&head));
    unsigned before=count;
    will_wcp_status_t rc=send_frame(ctx,mac_,data,length);
    if(rc!=WILL_WCP_OK)return rc;
    if(h.type==WILL_WCP_ECHO&&h.transaction==202&&
       h.fragment+1==h.count&&bi_delay){
        for(unsigned i=before;i<count;++i)packets[i].due+=45;
        bi_delay=false;
    }
    if(h.type==WILL_WCP_ECHO&&h.transaction==201&&bi_guard&&!h.fragment)
        assert(bi_done[0].calls||bi_rx[2]);
    return rc;
}
static bool bi_receive(will_wcp_t *w,const will_wcp_message_t *msg,void *ctx) {
    (void)w;(void)ctx;
    assert(msg->transaction>=200&&msg->transaction<203);
    unsigned i=msg->transaction-200;
    assert(msg->length==sizeof bi_data[i]&&!memcmp(msg->data,bi_data[i],msg->length));
    assert(bi_rx[i]++==0);return true;
}
static void bi_queue(unsigned i,unsigned node){
    will_wcp_options_t opt={.priority=WILL_WCP_P1,.reliable=true,.transaction=200+i};
    assert(will_wcp_send(nodes[node].wcp,3-node,WILL_WCP_ECHO,bi_data[i],
       sizeof bi_data[i],&opt,done,&bi_done[i],NULL)==WILL_WCP_OK);
}
static void test_multifrag_bidi(bool inbound){
    size=2;wide=serial_model=true;master=1;
    for(unsigned i=1;i<=2;++i){
        will_wcp_config_t c=node_config(i,1,false);
        c.multi_fragment=true;c.multifrag_policy=WILL_WCP_MULTIFRAG_BIDI;
        c.retry_ms=80;c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;c.transport.send=bi_send;
        nodes[i].wcp=will_wcp_create(&c);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,bi_receive,NULL));
    }
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<4096;++j)bi_data[i][j]=(uint8_t)(91*i+j*17);
    advance(1800);
    assert(will_wcp_peer_multifrag(nodes[1].wcp,2));
    will_wcp_stats_t s;
    if(inbound){
        bi_delay=true;bi_guard=true;bi_queue(2,2);
        for(unsigned i=0;i<30;++i){
            advance(1);will_wcp_stats(nodes[1].wcp,&s);
            if(s.reassembly_used)break;
        }
        assert(s.reassembly_used==1&&!bi_rx[2]);
    }
    bi_queue(0,1);bi_queue(1,1);
    for(unsigned i=0;i<400&&(!bi_done[0].calls||!bi_done[1].calls||
        (inbound&&!bi_done[2].calls));++i)advance(1);
    for(unsigned i=0;i<(inbound?3u:2u);++i)
        assert(bi_done[i].calls==1&&bi_done[i].status==WILL_WCP_OK&&bi_rx[i]==1);
    advance(20);
    will_wcp_stats(nodes[1].wcp,&s);
    if(inbound)assert(s.multifrag_bidi_defers==1);
    else assert(!s.multifrag_bidi_defers&&s.multifrag_overlap_starts==1&&s.multifrag_interleaves);
    printf("multifrag_bidi inbound=%u defers=%llu overlaps=%llu retries=%llu\n",inbound,
       (unsigned long long)s.multifrag_bidi_defers,
       (unsigned long long)s.multifrag_overlap_starts,(unsigned long long)s.fragment_retries);
}

static void test_single_fast(bool enabled){
    mp_bundle_test=true;
    mp_start(2,true);
    will_wcp_t *w=nodes[1].wcp;
    assert(will_wcp_set_single_fast(w,enabled));
    assert(will_wcp_set_control_bundle(w,true));
    will_wcp_reservation_t reserved; uint8_t *bytes;
    will_wcp_options_t opt={.priority=WILL_WCP_P2,.reliable=true,.transaction=555};
    assert(will_wcp_tx_reserve(w,2,WILL_WCP_ECHO,4,&opt,0,&reserved,&bytes)==WILL_WCP_OK);
    mp_length[0]=4;
    mp_queue(0,1,WILL_WCP_P0,NULL);
    mp_wait(1);mp_all_ok(1);
    will_wcp_stats_t a;
    will_wcp_stats(w,&a);
    /* A reservation in a different lane forbids bypassing ticket scan.
     * However it cannot be a P0 child, and one P0 is the primary itself. */
    assert(!a.single_fast_admit);
    assert(!!a.single_fast_bundle_skip==enabled);
    will_wcp_tx_release(reserved);
    mp_queue(1,1,WILL_WCP_P1,NULL);
    mp_wait(2);mp_all_ok(2);
    will_wcp_stats_t b;
    will_wcp_stats(w,&b);
    assert(!!b.single_fast_admit==enabled);
    assert(!b.multifrag_interleaves);
    printf("singlefast,%u,frames=%llu,retries=%llu,seq=%u,admit=%llu,bundle_skip=%llu\n",
       enabled,(unsigned long long)b.tx_frames,(unsigned long long)b.retries,mp_seq[1],
       (unsigned long long)b.single_fast_admit,(unsigned long long)b.single_fast_bundle_skip);
}
