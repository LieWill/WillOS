/* The trace is a caller-owned optional counter store. Verify its totals
 * against both WCP stats and the serial model's actual submitted frames. */
static void test_wcp_trace(void) {
    wide = true; serial_model = true;
    start_network(2);
    advance(100);
    will_wcp_trace_t trace[2] = {0};
    will_wcp_stats_t before[2], after[2];
    for (unsigned i=0; i<2; ++i) {
        will_wcp_stats(nodes[i+1].wcp,&before[i]);
        assert(will_wcp_trace_attach(nodes[i+1].wcp,&trace[i]));
    }
    uint64_t radio0=air_frames;
    const uint64_t echo0=air_types[WILL_WCP_ECHO];
    completion_t c={0};
    drop_type=WILL_WCP_ECHO; drops=1;
    will_wcp_options_t opts={.reliable=true,.priority=WILL_WCP_P1,.transaction=42};
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,sizeof(sample),&opts,done,&c,NULL)==WILL_WCP_OK);
    advance(1500);
    assert(c.calls==1 && c.status==WILL_WCP_OK && nodes[2].received==1);
    uint64_t counted=0;
    for (unsigned i=0;i<2;++i) {
        uint64_t tx=0,rx=0;
        for (unsigned t=0;t<WILL_WCP_TYPE_COUNT;++t) {tx+=trace[i].tx[t];rx+=trace[i].rx[t];}
        will_wcp_stats(nodes[i+1].wcp,&after[i]);
        assert(tx==after[i].tx_frames-before[i].tx_frames);
        assert(rx==after[i].rx_frames-before[i].rx_frames);
        assert(trace[i].ack_items>=trace[i].tx[WILL_WCP_ACK]+trace[i].tx[WILL_WCP_NACK]);
        assert(trace[i].window_items==trace[i].tx[WILL_WCP_WINDOW]);
        assert(trace[i].time_requests+trace[i].time_replies==trace[i].tx[WILL_WCP_TIME]);
        assert(trace[i].fast_fragments<=trace[i].retried_fragments);
        counted+=tx;
        assert(will_wcp_trace_attach(nodes[i+1].wcp,NULL));
    }
    assert(counted==air_frames-radio0);
    assert(trace[0].tx[WILL_WCP_ECHO]==air_types[WILL_WCP_ECHO]-echo0);
    assert(trace[0].new_fragments>0 && trace[0].retried_fragments>0);
    assert(trace[0].new_fragments+trace[0].retried_fragments==trace[0].tx[WILL_WCP_ECHO]);
    will_wcp_trace_t saved=trace[0];
    advance(1500);
    assert(!memcmp(&saved,&trace[0],sizeof(saved)));
    printf("wcp_trace,frames=%llu,new=%u,retry=%u,fast=%u\n",(unsigned long long)counted,
           trace[0].new_fragments,trace[0].retried_fragments,trace[0].fast_fragments);
}

/* Credit refusal must preserve the selected reliable frame, not consume
 * attempts or count as SDK BUSY. Also exercise generation-to-send stamp. */
static void test_lane_preflight(void) {
    wide=true;
    start_network(2);
    advance(100);
    will_wcp_trace_t t[2]={0};
    for (unsigned i=0;i<2;++i) {
        assert(will_wcp_trace_attach(nodes[i+1].wcp,&t[i]));
        assert(will_wcp_set_lane_preflight(nodes[i+1].wcp,true));
    }
    completion_t c={0};
    will_wcp_options_t opts={.reliable=true,.priority=WILL_WCP_P0,.transaction=99};
    preflight_node=1;preflight_type=WILL_WCP_ECHO;
    assert(will_wcp_send(nodes[1].wcp,2,WILL_WCP_ECHO,sample,16,&opts,done,&c,NULL)==WILL_WCP_OK);
    advance(30);
    assert(!c.calls && !nodes[2].received && t[0].preflight_blocked[0]>0);
    assert(!t[0].tx[WILL_WCP_ECHO] && !t[0].retry_single && !t[0].submit_busy);
    preflight_node=2;preflight_type=WILL_WCP_ACK;
    advance(10);
    assert(nodes[2].received==1 && !c.calls && t[1].preflight_control_blocked>0);
    preflight_node=0;
    advance(20);
    assert(c.calls==1 && c.status==WILL_WCP_OK && nodes[2].received==1);
    assert(t[0].tx[WILL_WCP_ECHO]==1 && !t[0].retry_single);
    assert(t[1].feedback_ack_sent>=1 && t[1].feedback_ack_wait_ms_total>=5);
    for (unsigned i=0;i<2;++i) assert(will_wcp_trace_attach(nodes[i+1].wcp,NULL));
    printf("lane_preflight,sender=%u,feedback=%u,ack_wait_ms=%u\n",
           t[0].preflight_blocked[0],t[1].preflight_control_blocked,t[1].feedback_ack_wait_ms_total);
}

/* Selected frame sees one refusal; repeated owner polls while credit is
 * unavailable must not encode/consume attempts. True expiry still runs. */
static void test_credit_event(void) {
    wide=true;
    /* Production uses the immutable initial config, not a benchmark-only
     * setter after creation, so exercise that exact entry path. */
    initial_credit_wait=true;start_network(2);initial_credit_wait=false;advance(100);
    will_wcp_t *w=nodes[1].wcp;
    will_wcp_trace_t t={0}; assert(will_wcp_trace_attach(w,&t));
    will_wcp_config_t unsupported=node_config(1,1,false);
    unsupported.credit_wait=true;unsupported.transport.credit_waiting=NULL;
    assert(!will_wcp_create(&unsupported));
    completion_t c={0};will_wcp_options_t o={.reliable=true,.priority=WILL_WCP_P0,.transaction=117};
    preflight_node=1;preflight_type=WILL_WCP_ECHO;
    assert(will_wcp_send(w,2,WILL_WCP_ECHO,sample,16,&o,done,&c,NULL)==WILL_WCP_OK);
    advance(1);
    assert(t.credit_wait_armed==1 && t.preflight_blocked[0]==1);
    uint64_t due=will_wcp_next_deadline(w);
    assert(due>will_wcp_now_ms(w)+1);
    advance(30);
    assert(t.credit_wait_suppressed>=30 && t.preflight_blocked[0]==1 && !t.tx[WILL_WCP_ECHO] && !c.calls);
    preflight_node=0; advance(20);
    assert(c.calls==1 && c.status==WILL_WCP_OK && nodes[2].received==1);
    assert(t.credit_wait_released==1 && t.tx[WILL_WCP_ECHO]==1 && !t.retry_single);
    assert(will_wcp_set_credit_wait(w,false));
    assert(will_wcp_set_credit_wait(w,true));
    c=(completion_t){0};o.transaction=118;preflight_node=1;
    assert(will_wcp_send_prefixed_until(w,2,WILL_WCP_ECHO,NULL,0,sample,16,&o,
               will_wcp_now_ms(w)+15,done,&c,NULL)==WILL_WCP_OK);
    advance(20);
    assert(c.calls==1 && c.status==WILL_WCP_TIMEOUT && nodes[2].received==1);
    preflight_node=0;advance(20);
    assert(will_wcp_trace_attach(w,NULL));
    printf("credit_event,armed=%u,suppressed=%u,released=%u,expiry=1\n",
           t.credit_wait_armed,t.credit_wait_suppressed,t.credit_wait_released);
}

/* A terminal ACK was physically available to the local RX queue before a
 * retry decision but owner delivered it later. The matched authenticated
 * packet proves local-late feedback in this model, not RF packet loss. */
static void test_feedback_observed(void) {
    wide=true;start_network(2);advance(110);
    will_wcp_t *w=nodes[1].wcp;will_wcp_trace_t t={0};
    assert(will_wcp_trace_attach(w,&t));
    completion_t c={0};will_wcp_options_t o={.reliable=true,.priority=WILL_WCP_P0,.transaction=119};
    assert(will_wcp_send(w,2,WILL_WCP_ECHO,sample,16,&o,done,&c,NULL)==WILL_WCP_OK);
    packet_t held={0};
    for(unsigned i=0;i<12&&!held.length;++i) {
        advance(1);
        for(unsigned j=0;j<count;++j) {
            will_wcp_header_t h={0};size_t head=0;
            if(packets[j].src==2&&packets[j].dst==1&&will_wcp_inspect(packets[j].data,packets[j].length,&h,&head)&&h.type==WILL_WCP_ACK) {
                held=packets[j];packets[j]=packets[--count];break;
            }
        }
    }
    assert(held.length && nodes[2].received==1 && !c.calls);
    advance((unsigned)(held.due>now?held.due-now:0));
    uint64_t enqueue=clock_ms(&nodes[1])*1000;
    drop_forever=WILL_WCP_ACK;
    for(unsigned i=0;i<100 && !t.retry_single;++i)advance(1);
    assert(t.retry_single && !c.calls);
    advance(3);
    uint64_t dispatch=clock_ms(&nodes[1])*1000;
    uint8_t address[6];mac(address,2);
    uint8_t bad[WILL_WCP_MAX_FRAME];memcpy(bad,held.data,held.length);bad[held.length-1]^=1;
    will_wcp_receive_observed(w,address,bad,held.length,enqueue,dispatch);
    assert(!c.calls && !t.feedback_observed);
    will_wcp_receive_observed(w,address,held.data,held.length,enqueue,dispatch);
    assert(c.calls==1 && c.status==WILL_WCP_OK && nodes[2].received==1);
    assert(t.feedback_observed==1 && t.feedback_retry_ordered==1 && t.feedback_retry_late_ack==1);
    assert(!t.feedback_retry_late_window && !t.feedback_retry_ambiguous && t.feedback_dispatch_us_total==dispatch-enqueue);
    assert(will_wcp_trace_attach(w,NULL));
    printf("feedback_observed,matched=%u,local_late_ack=%u,queue_us=%u\n",
           t.feedback_retry_ordered,t.feedback_retry_late_ack,t.feedback_dispatch_us_total);
}
