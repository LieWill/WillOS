/* Real WCP sender and receiver, deterministic serial channel. Only clean
 * feedback delivery delay is synthetic; dropped frames exercise real
 * selective retransmission/replay, no physical RF timing claim. */
static unsigned mr_ack_delay;
static will_wcp_status_t mr_send(void *ctx,const uint8_t mac_[6],
    const uint8_t *data,size_t length){
    will_wcp_header_t h;size_t header;
    assert(will_wcp_inspect(data,length,&h,&header));
    unsigned before=count;
    will_wcp_status_t rc=send_frame(ctx,mac_,data,length);
    if(rc==WILL_WCP_OK&&h.src==2&&h.dst==1&&h.type==WILL_WCP_ACK)
        for(unsigned i=before;i<count;++i)packets[i].due+=mr_ack_delay;
    return rc;
}
static void mr_wait(completion_t *c,unsigned timeout){
    for(unsigned i=0;!c->calls&&i<timeout;++i)advance(1);
    assert(c->calls==1);
}
static void mr_start(bool candidate,unsigned fixed,uint64_t epoch){
    for(unsigned i=1;i<=size;++i){
        will_wcp_config_t c=node_config(i,epoch,false);
        c.retry_ms=fixed;c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
        c.transport.send=mr_send;c.multi_rto=candidate;
        nodes[i].wcp=will_wcp_create(&c);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,receive_sample,&nodes[i]));
    }
    advance(1600);
}
static void mr_restart(bool candidate,unsigned fixed,uint64_t epoch){
    advance(200);
    for(unsigned i=1;i<=size;++i){will_wcp_destroy(nodes[i].wcp);nodes[i].wcp=NULL;}
    count=0;
    mr_start(candidate,fixed,epoch);
}
static void mr_account(const will_wcp_trace_t *t){
    for(unsigned i=0;i<3;++i)
        assert(t->multi_rtt_samples[i]==t->multi_window_samples[i]+t->multi_terminal_samples[i]);
}
static void test_multi_rto(bool candidate){
    size=2;wide=serial_model=true;master=1;
    mr_start(false,0,1);
    for(size_t i=0;i<sizeof(sample);++i)sample[i]=i*17;
    will_wcp_options_t opt={.priority=WILL_WCP_P2,.reliable=true};
    will_wcp_trace_t tx={0},rx={0};
    assert(will_wcp_trace_attach(nodes[1].wcp,&tx));
    assert(will_wcp_trace_attach(nodes[2].wcp,&rx));
    for(unsigned i=0;i<12;++i){
        completion_t c={0};
        assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,32,&opt,done,&c,NULL)==WILL_WCP_OK);
        mr_wait(&c,300);assert(c.status==WILL_WCP_OK);advance(12);
    }
    will_wcp_node_status_t peer;
    assert(will_wcp_node_status(nodes[1].wcp,2,&peer)&&peer.rto_ms==20&&tx.rtt_samples==12);
    assert(will_wcp_multi_rto(nodes[1].wcp,2,3)==60&&will_wcp_multi_rto(nodes[1].wcp,2,6)==60);
    assert(!will_wcp_multi_rto(nodes[1].wcp,2,1)&&!will_wcp_set_multi_rto(NULL,true));
    assert(will_wcp_set_multi_rto(nodes[1].wcp,candidate));
    unsigned received=nodes[2].received;
    mr_ack_delay=24;
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    completion_t c={0};
    uint64_t start=now;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,500);assert(c.status==WILL_WCP_OK);
    uint64_t elapsed=now-start;advance(120);
    assert(nodes[2].received==received+1);
    uint16_t class0=will_wcp_multi_rto(nodes[1].wcp,2,3);
    if(candidate){
        assert(!tx.retry_multi&&tx.multi_terminal_samples[0]==1&&tx.multi_rtt_samples[0]==1);
        assert(class0>60&&will_wcp_multi_rto(nodes[1].wcp,2,6)==60);
    }else assert(tx.retry_multi&&class0==60&&!tx.multi_rtt_samples[0]);
    assert(will_wcp_node_status(nodes[1].wcp,2,&peer)&&peer.rto_ms==20&&!tx.rtt_samples);
    mr_account(&tx);
    printf("multi_rto_delayed_ack,%s,elapsed_ms=%llu,retry_multi=%u,class0_rto=%u,class1_rto=%u,class0_samples=%u\n",
        candidate?"on":"off",(unsigned long long)elapsed,tx.retry_multi,class0,
        will_wcp_multi_rto(nodes[1].wcp,2,6),tx.multi_rtt_samples[0]);

    mr_ack_delay=0;memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,8192,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,1000);assert(c.status==WILL_WCP_OK);advance(120);
    assert(nodes[2].received==received+1&&will_wcp_multi_rto(nodes[1].wcp,2,3)==class0);
    if(candidate)assert(tx.multi_terminal_samples[1]==1&&!tx.multi_rtt_samples[0]);
    else assert(!tx.multi_rtt_samples[1]);

    /* Complete business data, lose its very first terminal ACK. The
     * bounded one-shot probe should elicit a replay ACK instead of a burst. */
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    drop_src=2;drop_type=WILL_WCP_ACK;drops=1;
    start=now;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,1000);assert(c.status==WILL_WCP_OK);elapsed=now-start;
    advance(120);drop_src=0;drop_type=0;
    assert(!drops&&nodes[2].received==received+1&&rx.rx_replay_duplicate);
    if(candidate)assert(tx.retry_multi==1&&tx.multi_probe_sent==1&&tx.multi_probe_deferred==2&&
                       tx.multi_probe_feedback==1&&tx.multi_karn_skips[0]&&
                       !tx.multi_rtt_samples[0]&&tx.multi_rto_backoffs[0]==1);
    else assert(!tx.multi_probe_sent);
    printf("multi_rto_lost_terminal,%s,elapsed_ms=%llu,retries=%u,probe=%u,deferred=%u,karn=%u\n",
        candidate?"on":"off",(unsigned long long)elapsed,tx.retry_multi,
        tx.multi_probe_sent,tx.multi_probe_deferred,tx.multi_karn_skips[0]);

    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    drop_src=1;drop_type=WILL_WCP_ECHO;drops=1;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,1000);assert(c.status==WILL_WCP_OK);advance(120);
    assert(!drops&&nodes[2].received==received+1&&tx.retry_fast==1&&!tx.multi_probe_sent);
    if(candidate)assert(!tx.multi_rto_backoffs[0]&&!tx.multi_rtt_samples[0]);
    drop_src=0;drop_type=0;

    /* Real two-fragment loss with all WINDOW feedback also lost: the one
     * probe cannot repair both, so the original retransmit fallback must
     * still send the remaining missing fragments. */
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    drop_type=WILL_WCP_ECHO;drops=2;drop_forever=WILL_WCP_WINDOW;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,1400);assert(c.status==WILL_WCP_OK);advance(120);
    assert(!drops&&nodes[2].received==received+1&&tx.retry_multi>=2);
    if(candidate)assert(tx.multi_probe_sent==1&&tx.multi_probe_deferred==2&&
        tx.multi_probe_feedback==1&&tx.multi_karn_skips[0]);
    printf("multi_rto_multiple_loss,%s,retries=%u,probe=%u,status=PASS\n",
        candidate?"on":"off",tx.retry_multi,tx.multi_probe_sent);
    drop_type=0;drop_forever=0;

    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;start=now;
    drop_forever=WILL_WCP_ACK;
    assert(will_wcp_send_prefixed_until(nodes[1].wcp,2,WILL_WCP_ECHO,NULL,0,sample,4096,
        &opt,clock_ms(&nodes[1])+25,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,100);assert(c.status==WILL_WCP_TIMEOUT&&now-start<=25&&!tx.multi_probe_sent);
    drop_forever=0;advance(100);
    assert(nodes[2].received==received+1);

    isolated=2;advance(3300);
    assert(will_wcp_node_status(nodes[1].wcp,2,&peer)&&!peer.online);
    assert(will_wcp_multi_rto(nodes[1].wcp,2,3)==60&&
           will_wcp_multi_rto(nodes[1].wcp,2,6)==60);
    isolated=0;advance(4500);
    assert(will_wcp_node_status(nodes[1].wcp,2,&peer)&&peer.online);
    assert(will_wcp_trace_attach(nodes[1].wcp,NULL));
    assert(will_wcp_trace_attach(nodes[2].wcp,NULL));

    /* Explicit fixed retry budgets never select independent adaptation. */
    mr_restart(candidate,20,2);
    memset(&tx,0,sizeof tx);assert(will_wcp_trace_attach(nodes[1].wcp,&tx));
    c=(completion_t){0};mr_ack_delay=24;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,500);assert(c.status==WILL_WCP_OK&&
        !will_wcp_multi_rto(nodes[1].wcp,2,3)&&!tx.multi_rtt_samples[0]&&!tx.multi_probe_sent);
    printf("multi_rto_fixed,%s,retries=%u,status=PASS\n",candidate?"on":"off",tx.retry_multi);
    assert(will_wcp_trace_attach(nodes[1].wcp,NULL));

    /* 250B link needs multiple windows, independent class 2. Confirm
     * fresh WINDOW observations never deadlock and don't train other bins. */
    wide=false;mr_ack_delay=0;
    mr_restart(candidate,0,3);
    memset(&tx,0,sizeof tx);assert(will_wcp_trace_attach(nodes[1].wcp,&tx));
    c=(completion_t){0};received=nodes[2].received;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&opt,done,&c,NULL)==WILL_WCP_OK);
    mr_wait(&c,1400);assert(c.status==WILL_WCP_OK&&nodes[2].received==received+1);
    if(candidate)assert(tx.multi_window_samples[2]&&tx.multi_rtt_samples[2]&&!tx.multi_rtt_samples[0]&&
        !tx.multi_rtt_samples[1]&&!tx.multi_probe_sent);
    else assert(!tx.multi_rtt_samples[2]);
    mr_account(&tx);
    printf("multi_rto_narrow,%s,window_samples=%u,terminal_samples=%u,class2_rto=%u,status=PASS\n",
        candidate?"on":"off",tx.multi_window_samples[2],tx.multi_terminal_samples[2],will_wcp_multi_rto(nodes[1].wcp,2,22));
    assert(will_wcp_trace_attach(nodes[1].wcp,NULL));
}
