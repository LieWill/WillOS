/* Synthetic delayed terminal feedback, deliberately no RF model. The
 * transport enqueues the same authenticated frame and only delays delivery
 * of receiver ACKs. The production WCP sender/receiver/replay remains real. */
static unsigned grace_ack_delay;
static will_wcp_status_t grace_send(void *ctx,const uint8_t address[6],
    const uint8_t *data,size_t length){
    will_wcp_header_t h;size_t header;
    assert(will_wcp_inspect(data,length,&h,&header));
    unsigned before=count;
    will_wcp_status_t rc=send_frame(ctx,address,data,length);
    if(rc==WILL_WCP_OK&&h.src==2&&h.dst==1&&h.type==WILL_WCP_ACK)
        for(unsigned i=before;i<count;++i)packets[i].due+=grace_ack_delay;
    return rc;
}
static void grace_wait(completion_t *c,unsigned timeout){
    for(unsigned i=0;!c->calls&&i<timeout;++i)advance(1);
    assert(c->calls==1);
}
static void grace_account(const will_wcp_trace_t *t){
    assert(t->retry_single+t->retry_multi==t->retry_fast+
        t->retry_deadline_single+t->retry_deadline_multi);
    assert(t->retry_multi==t->retry_multi_progress+t->retry_multi_no_progress);
    assert(t->retry_multi_full_sent<=t->retry_multi);
    assert(t->retry_fast<=t->retry_multi);
    unsigned hist=0;
    for(unsigned i=0;i<6;++i)hist+=t->rtt_sample_hist[i];
    assert(hist==t->rtt_samples);
}
static void test_feedback_grace(bool candidate){
    size=2;wide=serial_model=true;master=1;
    for(unsigned i=1;i<=size;++i){
        will_wcp_config_t c=node_config(i,1,false);
        c.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
        c.transport.send=grace_send;
        nodes[i].wcp=will_wcp_create(&c);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,receive_sample,&nodes[i]));
    }
    for(unsigned i=0;i<sizeof(sample);++i)sample[i]=i*17u;
    advance(1500);
    will_wcp_trace_t tx={0},rx={0};
    assert(will_wcp_trace_attach(nodes[1].wcp,&tx));
    assert(will_wcp_trace_attach(nodes[2].wcp,&rx));
    will_wcp_options_t o={.priority=WILL_WCP_P2,.reliable=true};
    for(unsigned i=0;i<12;++i){
        completion_t c={0};
        assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,32,&o,done,&c,NULL)==WILL_WCP_OK);
        grace_wait(&c,300);assert(c.status==WILL_WCP_OK);
        advance(12);
    }
    will_wcp_node_status_t before,after;
    assert(will_wcp_node_status(nodes[1].wcp,2,&before)&&before.clock_valid==false&&before.rto_ms==20);
    assert(tx.rtt_samples==12&&tx.rtt_sample_hist[0]==12);
    assert(!will_wcp_set_feedback_grace(NULL,20));
    assert(!will_wcp_set_feedback_grace(nodes[1].wcp,51));
    assert(will_wcp_set_feedback_grace(nodes[1].wcp,candidate?20:0));
    assert(will_wcp_node_status(nodes[1].wcp,2,&after)&&after.rto_ms==before.rto_ms);

    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    unsigned received=nodes[2].received;
    grace_ack_delay=24;
    completion_t c={0};uint64_t begin=now;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&o,done,&c,NULL)==WILL_WCP_OK);
    grace_wait(&c,500);
    assert(c.status==WILL_WCP_OK&&nodes[2].received==received+1);
    uint64_t elapsed=now-begin;
    advance(100);
    assert(nodes[2].received==received+1);
    grace_account(&tx);
    if(candidate){
        assert(tx.feedback_grace_applied==3&&tx.feedback_grace_ms_total==60);
        assert(!tx.retry_multi&&!rx.rx_replay_duplicate);
    }else{
        assert(!tx.feedback_grace_applied&&tx.retry_deadline_multi&&
               tx.retry_multi_full_sent&&rx.rx_replay_duplicate);
    }
    assert(rx.rx_complete_messages==1&&rx.rx_fragment_fresh==3);
    printf("feedback_grace_late_ack,%s,elapsed_ms=%llu,retry_multi=%u,timeout_retry=%u,full_sent_unknown=%u,replay_duplicate=%u,grace_applied=%u,grace_ms=%u\n",
        candidate?"on":"off",(unsigned long long)elapsed,tx.retry_multi,
        tx.retry_deadline_multi,tx.retry_multi_full_sent,rx.rx_replay_duplicate,
        tx.feedback_grace_applied,tx.feedback_grace_ms_total);

    /* Single-frame traffic never takes the fragment-only margin. */
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,32,&o,done,&c,NULL)==WILL_WCP_OK);
    grace_wait(&c,500);assert(c.status==WILL_WCP_OK);
    advance(100);
    assert(!tx.feedback_grace_applied&&tx.retry_single&&tx.retry_deadline_single&&
           !tx.rtt_samples&&!tx.retry_multi&&nodes[2].received==received+1);
    grace_account(&tx);

    /* A reported hole is expedited even when the clean-burst timer is
     * extended. Drop first fragment, allow later fresh fragments through. */
    grace_ack_delay=0;drop_type=WILL_WCP_ECHO;drop_src=1;drops=1;
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&o,done,&c,NULL)==WILL_WCP_OK);
    grace_wait(&c,500);assert(c.status==WILL_WCP_OK);
    advance(100);
    assert(!drops&&tx.retry_fast==1&&tx.retry_multi==1&&!tx.retry_deadline_multi&&
           nodes[2].received==received+1);
    grace_account(&tx);
    printf("feedback_grace_gap,%s,fast=%u,late_ms=%u,progress=%u,status=PASS\n",
        candidate?"on":"off",tx.retry_fast,tx.retry_late_ms_max,tx.retry_multi_progress);
    drop_type=0;drop_src=0;

    /* Accepted deadline is absolute. Lost terminal reply does not permit
     * extending it, requesting fake success or redelivering business. */
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    c=(completion_t){0};received=nodes[2].received;
    drop_forever=WILL_WCP_ACK;begin=now;
    uint64_t expiry=clock_ms(&nodes[1])+25;
    assert(will_wcp_send_prefixed_until(nodes[1].wcp,2,WILL_WCP_ECHO,NULL,0,sample,4096,
        &o,expiry,done,&c,NULL)==WILL_WCP_OK);
    grace_wait(&c,500);
    assert(c.status==WILL_WCP_TIMEOUT&&now-begin<=25);
    drop_forever=0;advance(100);
    assert(nodes[2].received==received+1);
    assert(will_wcp_trace_attach(nodes[1].wcp,NULL));
    assert(will_wcp_trace_attach(nodes[2].wcp,NULL));

    /* Recreate with a new boot identity and explicit fixed retry policy.
     * No old in-flight traffic is reused. Keep the candidate setting on
     * to prove the fixed budget, not just zero config, excludes the margin. */
    advance(200);
    for(unsigned i=1;i<=size;++i){
        will_wcp_destroy(nodes[i].wcp);nodes[i].wcp=NULL;
    }
    count=0;
    for(unsigned i=1;i<=size;++i){
        will_wcp_config_t fixed=node_config(i,2,false);
        fixed.retry_ms=20;
        fixed.time_sync_policy=WILL_TIME_SYNC_CONSUMER_ONLY;
        fixed.transport.send=grace_send;
        fixed.compact_feedback_grace_ms=candidate?20:0;
        nodes[i].wcp=will_wcp_create(&fixed);
        assert(nodes[i].wcp&&will_wcp_start(nodes[i].wcp)==WILL_WCP_OK);
        assert(will_wcp_register(nodes[i].wcp,WILL_WCP_ECHO,receive_sample,&nodes[i]));
    }
    advance(1500);
    memset(&tx,0,sizeof tx);memset(&rx,0,sizeof rx);
    assert(will_wcp_trace_attach(nodes[1].wcp,&tx));
    assert(will_wcp_trace_attach(nodes[2].wcp,&rx));
    grace_ack_delay=24;received=nodes[2].received;c=(completion_t){0};
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,4096,&o,done,&c,NULL)==WILL_WCP_OK);
    grace_wait(&c,500);assert(c.status==WILL_WCP_OK);
    advance(100);
    assert(!tx.feedback_grace_applied&&!tx.rtt_samples&&nodes[2].received==received+1);
    printf("feedback_grace_fixed,%s,retries=%u,grace_applied=%u,status=PASS\n",
        candidate?"on":"off",tx.retry_multi,tx.feedback_grace_applied);
    assert(will_wcp_trace_attach(nodes[1].wcp,NULL));
    assert(will_wcp_trace_attach(nodes[2].wcp,NULL));
}
