/* Targeted internal queue/timer invariants plus authenticated host link
 * faults. No changes to production wire format or hardware. */
#include "../../firmware/components/will_net/src/net_internal.h"
static void expect_feedback_send(will_wcp_t *w, uint8_t type) {
    unsigned before=count;
    assert(net_send_control(w)==NET_SEND_PROGRESS && count==before+1);
    will_wcp_header_t h; size_t header;
    assert(will_wcp_inspect(packets[before].data, packets[before].length, &h, &header));
    assert(h.type==type);
}
static void queue_hb(will_wcp_t *w, unsigned peer) {
    assert(net_control(w, peer, WILL_WCP_HEARTBEAT, w->peers[peer].status.epoch, 0, NULL, 0));
}
static void queue_feedback(will_wcp_t *w,unsigned peer,uint8_t type,unsigned seq) {
    uint8_t body[9]={WILL_WCP_P2,1};
    assert(net_control(w,peer,type,w->peers[peer].status.epoch,seq,body,
        type==WILL_WCP_WINDOW?9:1));
}
static void test_feedback_priority(void) {
    wide=true;
    start_network(3);
    will_wcp_t *w=nodes[1].wcp;
    while(w->control_count) assert(net_send_control(w)==NET_SEND_PROGRESS);
    will_wcp_trace_t t={0};
    assert(will_wcp_trace_attach(w,&t));
    /* FIFO by default, including feedback. */
    queue_hb(w,2); queue_feedback(w,2,WILL_WCP_ACK,100);
    expect_feedback_send(w,WILL_WCP_HEARTBEAT); expect_feedback_send(w,WILL_WCP_ACK);
    assert(!t.feedback_priority_overtakes);
    assert(will_wcp_set_feedback_priority(w,true));
    /* Exercise wrapped indices and physical-slot trace stamp movement. */
    for(unsigned i=0;i<15;i++){queue_hb(w,2);expect_feedback_send(w,WILL_WCP_HEARTBEAT);}
    queue_hb(w,2);
    queue_feedback(w,2,WILL_WCP_ACK,101);
    queue_feedback(w,2,WILL_WCP_WINDOW,102);
    queue_feedback(w,2,WILL_WCP_NACK,103);
    assert(will_wcp_set_lane_preflight(w,true));
    preflight_node=1;preflight_type=WILL_WCP_ACK;
    assert(net_send_control(w)==NET_SEND_BUSY && w->control_count==4 &&
        !t.feedback_priority_overtakes);
    preflight_node=0;
    expect_feedback_send(w,WILL_WCP_ACK);
    expect_feedback_send(w,WILL_WCP_WINDOW);
    expect_feedback_send(w,WILL_WCP_HEARTBEAT);
    expect_feedback_send(w,WILL_WCP_NACK);
    assert(t.feedback_priority_overtakes==2 && t.feedback_priority_fairness==1);
    assert(!t.control_stamp_valid && !w->control_count);
    assert(will_wcp_set_lane_preflight(w,false));
    /* Never bypass CANCEL, an earlier NACK, or peer/epoch boundary. */
    queue_hb(w,2);
    queue_feedback(w,2,WILL_WCP_CANCEL,104);
    queue_feedback(w,2,WILL_WCP_ACK,105);
    expect_feedback_send(w,WILL_WCP_HEARTBEAT);
    expect_feedback_send(w,WILL_WCP_CANCEL);
    expect_feedback_send(w,WILL_WCP_ACK);
    queue_hb(w,2);queue_feedback(w,3,WILL_WCP_ACK,106);
    expect_feedback_send(w,WILL_WCP_HEARTBEAT);expect_feedback_send(w,WILL_WCP_ACK);
    queue_hb(w,2);
    uint8_t lane=WILL_WCP_P2;
    assert(net_control(w,2,WILL_WCP_ACK,w->peers[2].status.epoch+1,107,&lane,1));
    expect_feedback_send(w,WILL_WCP_HEARTBEAT);expect_feedback_send(w,WILL_WCP_ACK);
    /* Queued progress superseded by matching terminal and identical bitmap
     * merges retain normal v8 semantics. */
    queue_hb(w,2);queue_feedback(w,2,WILL_WCP_WINDOW,108);
    queue_feedback(w,2,WILL_WCP_ACK,108);
    assert(w->control_count==2);
    expect_feedback_send(w,WILL_WCP_ACK);expect_feedback_send(w,WILL_WCP_HEARTBEAT);
    /* Four-control burst still yields a P0 application chance while feedback
     * remains outstanding. */
    for(unsigned i=0;i<4;i++) {
        queue_hb(w,2);queue_feedback(w,2,WILL_WCP_WINDOW,200+i);
    }
    completion_t c={0};uint32_t ticket=0;
    will_wcp_options_t opts={.priority=WILL_WCP_P0,.reliable=true,.transaction=999};
    assert(will_wcp_send(w,2,WILL_WCP_ECHO,sample,16,&opts,done,&c,&ticket)==WILL_WCP_OK);
    unsigned start=count;
    w->control_burst=0;
    will_wcp_flush(w);
    bool app=false;
    for(unsigned i=start;i<count && i<start+5;i++){
        will_wcp_header_t h; size_t header;
        assert(will_wcp_inspect(packets[i].data,packets[i].length,&h,&header));
        app|=h.type==WILL_WCP_ECHO;
    }
    assert(app);
    assert(will_wcp_cancel(w,ticket) && c.calls==1 && c.status==WILL_WCP_CANCELLED);
    assert(will_wcp_trace_attach(w,NULL));
    printf("feedback_priority,overtakes=%u,fairness=%u,stamps=%u\n",
        t.feedback_priority_overtakes,t.feedback_priority_fairness,t.control_stamp_valid);
}
static assembly_t *test_assembly(will_wcp_t *w, unsigned peer) {
    for(unsigned i=0;i<RX_SLOTS;i++) if(w->rx[i].header.src==peer) return &w->rx[i];
    return NULL;
}
static void injected_fragment(will_wcp_t *w,unsigned seq,unsigned count,unsigned f) {
    will_wcp_header_t h={.src=2,.dst=1,.type=WILL_WCP_ECHO,
        .flags=WILL_WCP_P2|WILL_WCP_RELIABLE,.epoch=w->peers[2].status.epoch,
        .target_epoch=w->config.epoch,.sequence=seq,.transaction=seq,
        .fragment=f,.count=count,.stride=4,.length=4};
    net_application(w,&w->peers[2],&h,sample+f*4,true);
}
static void test_feedback_window_schedule(void) {
    wide=true; start_network(2);
    will_wcp_t *w=nodes[1].wcp;
    assert(w->adaptive && w->peers[2].status.compact);
    assert(will_wcp_set_feedback_priority(w,true));
    will_wcp_trace_t t={0};assert(will_wcp_trace_attach(w,&t));
    /* Directly exercise authenticated-application receive state with a
     * short contiguous burst: no progress WINDOW before completion. */
    uint64_t tick=w->now;
    for(unsigned f=0;f<6;f++) {
        will_wcp_advance(w,++tick);
        injected_fragment(w,100,6,f);
    }
    assert(!test_assembly(w,2) && nodes[1].received==1 && !t.feedback_generated_window);
    /* A real hole sets immediate-ish due; later arrival cannot defer it.
     * Duplicates repair feedback without re-running the handler. */
    will_wcp_advance(w,++tick);injected_fragment(w,101,6,0);
    will_wcp_advance(w,++tick);injected_fragment(w,101,6,2);
    assembly_t *a=test_assembly(w,2);assert(a && a->report_due==tick+1);
    injected_fragment(w,101,6,1);
    injected_fragment(w,101,6,2);
    assert(a->report_due==tick+1);
    will_wcp_advance(w,++tick);
    assert(t.feedback_gap_reports==1);
    for(unsigned f=3;f<6;f++) {will_wcp_advance(w,++tick);injected_fragment(w,101,6,f);}
    assert(!test_assembly(w,2) && nodes[1].received==2);
    /* >6 compact fragments require progress credits. At six new fragments
     * the report is due despite continuous progress. */
    for(unsigned f=0;f<6;f++) {injected_fragment(w,102,9,f);}
    a=test_assembly(w,2);
    assert(a && a->report_due==tick+1);
    will_wcp_advance(w,++tick);
    assert(t.feedback_progress_reports==1 && !a->report_due);
    for(unsigned f=6;f<9;f++) injected_fragment(w,102,9,f);
    assert(!test_assembly(w,2) && nodes[1].received==3);
    /* Partial contiguous burst eventually emits quiet report. */
    injected_fragment(w,103,6,0);a=test_assembly(w,2);
    assert(a && a->report_due==tick+8);
    tick+=8;will_wcp_advance(w,tick);
    assert(t.feedback_quiet_reports==1);
    /* Old/fixed receiver modes are untouched by the optional policy. */
    assert(will_wcp_set_feedback_priority(w,false));
    for(unsigned f=1;f<6;f++) injected_fragment(w,103,6,f);
    assert(!test_assembly(w,2) && nodes[1].received==4);
    assert(will_wcp_trace_attach(w,NULL));
    printf("feedback_schedule,gap=%u,progress=%u,quiet=%u\n",
        t.feedback_gap_reports,t.feedback_progress_reports,t.feedback_quiet_reports);
}
static int feedback_drop_fragment=-1;
static will_wcp_status_t feedback_fault_send(void *ctx,const uint8_t addr[6],
    const uint8_t *data,size_t len) {
    unsigned prev=count;
    will_wcp_status_t st=send_frame(ctx,addr,data,len);
    if(st==WILL_WCP_OK && feedback_drop_fragment>=0 && count==prev+1) {
        will_wcp_header_t h;size_t header;
        assert(will_wcp_inspect(data,len,&h,&header));
        if(h.type==WILL_WCP_ECHO && h.count>1 && h.fragment==(unsigned)feedback_drop_fragment) {
            --count;feedback_drop_fragment=-1;
        }
    }
    return st;
}
static void test_feedback_loss(void) {
    wide=true;serial_model=true;start_network(2);
    will_wcp_t *tx=nodes[1].wcp,*rx=nodes[2].wcp;
    assert(will_wcp_set_feedback_priority(tx,true) && will_wcp_set_feedback_priority(rx,true));
    tx->config.transport.send=feedback_fault_send;
    will_wcp_trace_t t={0};assert(will_wcp_trace_attach(rx,&t));
    const int lost[]={-1,0,2,5,-1};
    for(unsigned k=0;k<sizeof lost/sizeof lost[0];k++) {
        feedback_drop_fragment=lost[k];
        if(k==4){drop_type=WILL_WCP_ACK;drop_src=2;drops=1;}
        completion_t c={0};unsigned before=nodes[2].received;
        will_wcp_options_t opts={.priority=WILL_WCP_P2,.reliable=true,.transaction=500+k};
        assert(will_wcp_send(tx,2,WILL_WCP_ECHO,sample,sizeof sample,&opts,done,&c,NULL)==WILL_WCP_OK);
        advance(1500);
        assert(c.calls==1 && c.status==WILL_WCP_OK && nodes[2].received==before+1);
        assert(feedback_drop_fragment==-1 && !drops);
        drop_type=drop_src=0;
    }
    assert(t.feedback_gap_reports && t.rx_replay_duplicate);
    assert(will_wcp_trace_attach(rx,NULL));
    printf("feedback_loss,gap=%u,quiet=%u,duplicate=%u\n",
        t.feedback_gap_reports,t.feedback_quiet_reports,t.rx_replay_duplicate);
}
