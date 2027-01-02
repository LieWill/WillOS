typedef struct {
    unsigned calls;
    will_wcp_rpc_result_t result;
    uint8_t status;
    uint32_t value;
} runtime_apply_report_t;

static void runtime_apply_report(will_wcp_rpc_result_t result,
                                 const uint8_t *data, size_t size, void *ctx) {
    runtime_apply_report_t *report = ctx;
    report->calls++;
    report->result = result;
    if (result == WILL_WCP_RPC_OK) {
        assert(size == WILL_RPC_APPLY_REPLY_SIZE);
        report->status = data[0];
        report->value = will_wcp_read_le(data + 1, 4);
    } else {
        assert(!size);
    }
}

static runtime_apply_report_t runtime_apply_call(will_runtime_t *source,
    const will_apply_request_t *request, bool query) {
    runtime_apply_report_t report = {0};
    assert(will_runtime_apply(source, request, query, 180,
                              runtime_apply_report, &report) == WILL_WCP_OK);
    assert(will_runtime_deadline_ms(source) <= clock_ms(&nodes[1]) + 180);
    advance(200);
    assert(report.calls == 1);
    return report;
}

static void runtime_count_action(will_runtime_t *r, void *ctx) {
    assert(r); ++*(unsigned *)ctx;
}

static void runtime_control_action(will_runtime_t *r, void *ctx) {
    ++*(unsigned *)ctx;
    const will_wcp_options_t opt={WILL_WCP_P0,true,9999};
    uint8_t value=0;
    assert(will_wcp_send(will_runtime_transport(r),2,WILL_WCP_ECHO,
                         &value,1,&opt,NULL,NULL,NULL)==WILL_WCP_OK);
}
static void *runtime_budget_nonowner(void *ctx) {
    assert(!will_runtime_set_control_budget(ctx,true));
    return NULL;
}
static void runtime_budget_test(will_runtime_t *r) {
    unsigned actions=0;
    uint64_t now=clock_ms(&nodes[1]);
    will_runtime_owner_stats_t before,after;
    pthread_t t;
    assert(!pthread_create(&t,NULL,runtime_budget_nonowner,r));
    assert(!pthread_join(t,NULL));
    assert(will_runtime_set_control_budget(r,false));
    assert(will_runtime_post(r,runtime_control_action,&actions)==WILL_OK);
    for(unsigned i=1;i<8;++i)assert(will_runtime_post(r,runtime_count_action,&actions)==WILL_OK);
    will_runtime_update(r,now);
    assert(actions==8);
    advance(100);
    assert(will_runtime_set_control_budget(r,true));
    actions=0;
    for(unsigned i=0;i<8;++i)assert(will_runtime_post(r,runtime_count_action,&actions)==WILL_OK);
    now=clock_ms(&nodes[1]);
    will_runtime_update(r,now);
    assert(actions==8); /* no pressure retains full batch */
    actions=0;
    will_runtime_owner_stats(r,&before);
    assert(will_runtime_post(r,runtime_control_action,&actions)==WILL_OK);
    for(unsigned i=1;i<8;++i)assert(will_runtime_post(r,runtime_count_action,&actions)==WILL_OK);
    will_runtime_update(r,now);
    will_runtime_owner_stats(r,&after);
    assert(actions==2 && after.action_runs==before.action_runs+2 &&
           after.action_pressure_yields==before.action_pressure_yields+1);
    /* The remaining FIFO remains visible to the next owner turn. */
    assert(will_runtime_prepare_wait(r)==0);
    advance(100);
    assert(actions==8);
    assert(will_runtime_set_control_budget(r,false));
}
typedef struct { will_runtime_t *runtime; unsigned count; } self_wake_t;
static void runtime_reentrant_action(will_runtime_t *r, void *ctx) {
    self_wake_t *state=ctx;
    ++state->count;
    assert(will_runtime_post(r,runtime_count_action,&state->count)==WILL_OK);
}
static void *runtime_external_wake(void *ctx) {
    self_wake_t *state=ctx;
    assert(!will_runtime_set_owner_self_wake_elision(state->runtime,false));
    assert(will_runtime_post(state->runtime,runtime_count_action,&state->count)==WILL_OK);
    return NULL;
}
static void runtime_self_wake_test(will_runtime_t *r) {
    self_wake_t state={r,0};
    will_runtime_owner_stats_t before,after;
    uint64_t now=clock_ms(&nodes[1]);
    assert(will_runtime_set_owner_self_wake_elision(r,false));
    will_runtime_owner_stats(r,&before);
    assert(will_runtime_post(r,runtime_count_action,&state.count)==WILL_OK);
    assert(will_runtime_prepare_wait(r)==0);
    will_runtime_update(r,now);
    will_runtime_owner_stats(r,&after);
    assert(state.count==1 && after.self_wakes_elided==before.self_wakes_elided);
    assert(will_runtime_set_owner_self_wake_elision(r,true));
    assert(will_runtime_prepare_wait(r)>now);
    assert(will_runtime_post(r,runtime_reentrant_action,&state)==WILL_OK);
    assert(will_runtime_prepare_wait(r)==0);
    will_runtime_update(r,now);
    will_runtime_owner_stats(r,&after);
    assert(state.count==3 && after.self_wakes_elided==before.self_wakes_elided+2);
    /* The reentrant post dirties ACTIONS and is consumed exactly once;
     * after one harmless catch-up update, owner can sleep again. */
    will_runtime_update(r,now);
    assert(will_runtime_prepare_wait(r)>now);
    pthread_t t;
    assert(!pthread_create(&t,NULL,runtime_external_wake,&state));
    assert(!pthread_join(t,NULL));
    assert(will_runtime_prepare_wait(r)==0);
    will_runtime_update(r,now);
    will_runtime_owner_stats(r,&after);
    assert(state.count==4 && after.self_wakes_elided==before.self_wakes_elided+2);
    assert(will_runtime_prepare_wait(r)>now);
    assert(will_runtime_set_owner_self_wake_elision(r,false));
}

static void runtime_cancelled_self_wake(will_runtime_t *r, void *ctx) {
    self_wake_t *state=ctx;
    assert(!r);
    assert(!will_runtime_set_owner_self_wake_elision(state->runtime,false));
    assert(will_runtime_post(state->runtime,runtime_count_action,&state->count)==WILL_ERR_CANCELLED);
    ++state->count;
}
static void test_runtime_replay_ready(void) {
    const will_apply_entry_t method = {1, 1, apply_increment};
    will_runtime_config_t config = {
        .master = 1, .roster = 3, .page_size = 4096,
        .methods = &method, .method_count = 1,
    };
    size = 2;
    for (unsigned i = 1; i <= size; ++i) {
        config.network = node_config(i, 1, false);
        config.scan_all_deadlines = i == 2; /* same host network, reference scan policy */
        nodes[i].runtime = will_runtime_open(&config);
        assert(nodes[i].runtime);
        nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
        assert(!will_runtime_deadline_ms(nodes[i].runtime));
    }
    advance(500);
    will_runtime_t *source = nodes[1].runtime;
    will_wdsm_memory_t *owner = will_runtime_memory(nodes[2].runtime);
    for (unsigned i = 1; i <= size; ++i) {
        assert(will_runtime_state(nodes[i].runtime) == WILL_RUNTIME_ACTIVE);
        will_runtime_t *runtime=nodes[i].runtime;
        uint64_t now=clock_ms(&nodes[i]), due=will_runtime_deadline_ms(runtime);
        assert(due > now);
        will_runtime_owner_stats_t before, after, again;
        will_runtime_owner_stats(runtime,&before);
        assert(will_runtime_prepare_wait(runtime)==due);
        will_runtime_update(runtime,now); /* no transport/application mutation */
        will_runtime_owner_stats(runtime,&after);
        assert(after.prepare_wait_calls==before.prepare_wait_calls+1);
        assert(after.deadline_cached_updates==before.deadline_cached_updates+(i==1));
        for(unsigned k=0;k<WILL_RUNTIME_SERVICE_COUNT;k++) {
            assert(after.deadline_scans[k]==before.deadline_scans[k]+(i==1?1:2));
            assert(after.deadline_skips[k]==before.deadline_skips[k]+(i==1));
            assert(after.service_polls[k]==before.service_polls[k]);
        }
        will_runtime_update(runtime,now); /* cannot consume same snapshot twice */
        will_runtime_owner_stats(runtime,&again);
        assert(again.deadline_cached_updates==after.deadline_cached_updates);
        for(unsigned k=0;k<WILL_RUNTIME_SERVICE_COUNT;k++)
            assert(again.deadline_scans[k]==after.deadline_scans[k]+1);
        assert(will_runtime_prepare_wait(runtime)>now);
        unsigned actions=0;
        assert(will_runtime_post(runtime,runtime_count_action,&actions)==WILL_OK);
        will_runtime_update(runtime,now); /* worker/queue dirty invalidates snapshot */
        will_runtime_owner_stats(runtime,&after);
        assert(actions==1 && after.deadline_cached_updates==again.deadline_cached_updates);
        assert(after.service_polls[WILL_RUNTIME_SERVICE_ACTIONS]==again.service_polls[WILL_RUNTIME_SERVICE_ACTIONS]+1);
    }
    runtime_self_wake_test(source);
    runtime_budget_test(source);
    address_result_t allocated = {0};
    will_mem_ref_t ref;
    assert(will_mem_alloc(owner, 4096, &ref, 1000, node_two_done, &allocated) ==
           WILL_OK);
    advance(300);
    assert(allocated.calls == 1 && allocated.status == WILL_OK);

    will_apply_request_t request = {ref, 2, 1, 1, 1, 0, 4096, 1, 1, 1};
    runtime_apply_report_t report = runtime_apply_call(source, &request, true);
    assert(report.result == WILL_WCP_RPC_MISSING);
    drop_forever = WILL_WCP_APPLY_RESULT;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_TIMEOUT);
    drop_forever = 0;
    advance(600);

    for (unsigned query = 0; query <= 1; ++query) {
        report = runtime_apply_call(source, &request, query);
        assert(report.result == WILL_WCP_RPC_OK && !report.status &&
               report.value == 1);
    }
    will_apply_request_t conflicting = request;
    conflicting.argument = 0;
    report = runtime_apply_call(source, &conflicting, false);
    assert(report.result == WILL_WCP_RPC_DENIED);
    request.request++;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_OK && !report.status && report.value == 2);
    request.request--;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_MISSING);

    uint8_t byte = 0;
    assert(will_mem_read(owner, ref, 4095, &byte, 1) == WILL_OK && byte == 2);
    for (unsigned i = 1; i <= size; ++i) {
        self_wake_t closing={nodes[i].runtime,0};
        assert(will_runtime_set_owner_self_wake_elision(closing.runtime,true));
        assert(will_runtime_post(closing.runtime,runtime_cancelled_self_wake,&closing)==WILL_OK);
        assert(will_runtime_close(nodes[i].runtime) == WILL_OK);
        assert(closing.count==1);
        nodes[i].runtime = NULL;
        nodes[i].wcp = NULL;
    }
}

#include "willos/runtime/access.h"

typedef struct { unsigned calls; will_status_t status; } access_result_t;
static void access_fetch_done(will_status_t rc, void *ctx) {
    access_result_t *r = ctx;
    ++r->calls;
    r->status = rc;
}
static void access_move_done(will_status_t rc, will_page_id_t page, void *ctx) {
    (void)page;
    access_fetch_done(rc, ctx);
}
static void access_wait(access_result_t *r) {
    for (unsigned i=0; !r->calls && i<2000; ++i) advance(1);
    assert(r->calls == 1 && r->status == WILL_OK);
}
static void access_measure(const char *name, uint64_t tick, uint64_t frames) {
    printf("access,%s,sim_ms=%llu,frames=%llu\n", name,
           (unsigned long long)(now-tick), (unsigned long long)(air_frames-frames));
}
static void test_access_intent(void) {
    serial_model = wide = true;
    master = 1; size = 2;
    const will_apply_entry_t method = {1, 1, apply_increment};
    will_runtime_config_t config = {.master=1, .roster=3, .page_size=4096,
                                    .methods=&method, .method_count=1};
    for (unsigned i=1;i<=size;++i) {
        config.network = node_config(i, 1, false);
        nodes[i].runtime = will_runtime_open(&config);
        assert(nodes[i].runtime);
        nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
    }
    advance(1000);
    will_runtime_t *caller = nodes[1].runtime, *owner = nodes[2].runtime;
    will_wdsm_memory_t *local = will_runtime_memory(owner), *remote = will_runtime_memory(caller);
    access_result_t r={0};
    will_mem_ref_t ref;
    assert(will_mem_alloc(local,4096,&ref,500,access_move_done,&r)==WILL_OK);
    access_wait(&r);
    uint32_t first = 0x11223344, second=0xAABBCCDD, got=0;
    assert(will_mem_write(local,ref,0,&first,4)==WILL_OK);
    assert(will_mem_write(local,ref,4,&second,4)==WILL_OK);
    advance(100);
    will_access_request_t q={.ref=ref, .offset=0, .length=4,
                             .intent=WILL_ACCESS_SNAPSHOT,.same_snapshot=true};
    will_access_plan_t a,b,merged,p;
    assert(will_runtime_access_plan(caller,&q,&a)==WILL_OK && a.route==WILL_ACCESS_FETCH);
    assert(will_runtime_access_plan(owner,&q,&p)==WILL_OK && p.route==WILL_ACCESS_LOCAL_READ);
    q.offset=4;
    assert(will_runtime_access_plan(caller,&q,&b)==WILL_OK && will_access_coalesce(&a,&b,&merged));
    assert(merged.request.length==8 && merged.request.offset==0);
    b.request.same_snapshot=false;
    assert(!will_access_coalesce(&a,&b,&merged));
    b.request.same_snapshot=true;b.owner_epoch++;
    assert(!will_access_coalesce(&a,&b,&merged));
    will_access_cost_hint_t cost={.requester=a.requester,.owner=a.owner,.owner_epoch=a.owner_epoch,
        .observed_ms=now,.view=a.view,.term=a.term,.ownership=a.ownership,
        .leader=a.leader,.leader_epoch=a.leader_epoch,
        .generation=ref.generation,.address=ref.address,.offset=0,.length=4,
        .route=a.route,.total_us=12000};
    uint64_t estimate=0;
    assert(will_access_cost(&a,&cost,now,5,&estimate)&&estimate==12000);
    assert(!will_access_cost(&a,&cost,now+6,5,&estimate));
    cost.leader_epoch++;
    assert(!will_access_cost(&a,&cost,now,5,&estimate));
    cost.leader_epoch--;
    q.offset=4094;
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_ERR_INVALID);
    q.offset=0;q.ref.generation++;
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_ERR_STALE);
    q.ref=ref;q.intent=WILL_ACCESS_LOCAL_WRITE;
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_ERR_REJECTED);
    assert(will_runtime_access_plan(owner,&q,&p)==WILL_OK && p.route==WILL_ACCESS_WRITE);

    uint64_t t=now,f=air_frames;
    assert(will_mem_read(local,ref,0,&got,4)==WILL_OK && got==first);
    access_measure("local4B",t,f);
    t=now;f=air_frames;r=(access_result_t){0};
    assert(will_mem_fetch(remote,ref,0,&got,4,500,access_fetch_done,&r)==WILL_OK);
    access_wait(&r); assert(got==first);
    access_measure("fetch4B",t,f);
    advance(100);
    uint32_t pair[2]={0};
    t=now;f=air_frames;
    for (unsigned i=0;i<2;++i) {
        r=(access_result_t){0};
        assert(will_mem_fetch(remote,ref,i*4,&pair[i],4,500,access_fetch_done,&r)==WILL_OK);
        access_wait(&r);
    }
    assert(pair[0]==first&&pair[1]==second);
    access_measure("two_fetch4B",t,f);
    advance(100);
    t=now;f=air_frames;r=(access_result_t){0};memset(pair,0,sizeof(pair));
    assert(will_mem_fetch(remote,ref,merged.request.offset,pair,merged.request.length,500,
        access_fetch_done,&r)==WILL_OK);
    access_wait(&r);assert(pair[0]==first&&pair[1]==second);
    access_measure("one_fetch8B",t,f);
    advance(100);

    q.intent=WILL_ACCESS_REGISTERED_APPLY;q.offset=0;q.length=4096;q.method=1;q.method_version=1;
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_OK&&p.route==WILL_ACCESS_OWNER_APPLY);
    will_apply_request_t apply={.ref=ref,.owner=p.owner,.owner_epoch=p.owner_epoch,
        .request=1,.ownership=p.ownership,.offset=0,.length=4096,.function=1,.version=1,.argument=1};
    runtime_apply_report_t report={0};
    t=now;f=air_frames;
    assert(will_runtime_apply(caller,&apply,false,500,runtime_apply_report,&report)==WILL_WCP_OK);
    for(unsigned i=0;!report.calls&&i<2000;++i) advance(1);
    assert(report.calls==1&&report.result==WILL_WCP_RPC_OK&&!report.status&&report.value==1);
    access_measure("owner_apply",t,f);
    uint8_t last=0;
    assert(will_mem_read(local,ref,4095,&last,1)==WILL_OK&&last==1);
    last=0;assert(will_mem_write(local,ref,4095,&last,1)==WILL_OK);
    advance(100);
    q.intent=WILL_ACCESS_EXCLUSIVE;
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_OK&&p.route==WILL_ACCESS_ACQUIRE);
    assert(will_runtime_access_plan(owner,&q,&p)==WILL_OK&&p.route==WILL_ACCESS_KEEP_OWNER);
    t=now;f=air_frames;r=(access_result_t){0};
    assert(will_mem_acquire(remote,ref,1000,access_move_done,&r)==WILL_OK);
    access_wait(&r);
    uint8_t block[4096];uint32_t value=0;
    assert(will_mem_read(remote,ref,0,block,sizeof(block))==WILL_OK);
    assert(apply_increment(block,sizeof(block),1,&value)&&value==report.value);
    assert(will_mem_write(remote,ref,0,block,sizeof(block))==WILL_OK);
    access_measure("move_and_compute",t,f);
    r=(access_result_t){0};
    will_status_t rc = WILL_ERR_BUSY;
    for (unsigned i=0; i<500; ++i) {
        rc = will_runtime_access_plan(owner,&q,&p);
        if (rc == WILL_OK && p.route == WILL_ACCESS_ACQUIRE) {
            rc = will_mem_acquire(local,ref,1000,access_move_done,&r);
            if (rc == WILL_OK) break;
        }
        advance(1);
    }
    assert(rc==WILL_OK && p.route==WILL_ACCESS_ACQUIRE);
    access_wait(&r);
    assert(will_mem_read(local,ref,4095,&last,1)==WILL_OK&&last==1);
    access_measure("move_compute_return",t,f);
    /* No stale plan may be used as an authorization after ownership changed. */
    assert(will_runtime_access_plan(caller,&q,&p)==WILL_OK&&p.ownership!=a.ownership);
    assert(!will_access_cost(&p,&cost,now,10000,&estimate));
    for(unsigned i=1;i<=size;++i){
        assert(will_runtime_close(nodes[i].runtime)==WILL_OK);
        nodes[i].runtime=NULL;nodes[i].wcp=NULL;
    }
}
