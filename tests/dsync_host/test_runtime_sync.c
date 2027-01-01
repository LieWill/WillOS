#include "willos/runtime/sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdint.h>

/* Exercise the actual blocking wrapper with a controllable owner queue and
 * adapter. This is a host lifetime test, not transport or RF simulation. */
struct will_runtime { int dummy; };
struct will_dsync { int dummy; };
static struct will_runtime r;
static struct will_dsync ds;
static pthread_t owner;
static pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv=PTHREAD_COND_INITIALIZER;
static struct {will_runtime_action_t run;void *ctx;} actions[8];
static unsigned head,tail;
static will_dsync_done_t pending;
static void *pending_ctx;
static will_dsync_request_t accepted;
static unsigned detached,submitted;
static bool fail_post, immediate, completed;

bool will_runtime_application_task(const will_runtime_t *rt) {
    return rt==&r && !pthread_equal(pthread_self(),owner);
}
will_status_t will_runtime_post(will_runtime_t *rt,will_runtime_action_t fn,void *ctx) {
    assert(rt==&r);
    pthread_mutex_lock(&mu);
    if (fail_post) { pthread_mutex_unlock(&mu);return WILL_ERR_BUSY; }
    assert(tail-head<8);
    actions[tail%8].run=fn;actions[tail%8].ctx=ctx; ++tail;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    return WILL_OK;
}
will_dsync_t *will_runtime_sync(will_runtime_t *rt) { assert(rt==&r); return &ds; }
static void reply(void) {
    assert(pending);
    will_dsync_done_t done=pending; void *ctx=pending_ctx;
    pending=NULL;pending_ctx=NULL;
    const will_dsync_result_t res={.ref=accepted.ref,.seq=accepted.seq,.lane=accepted.lane,
        .status=WILL_DSYNC_GRANTED,.value=17,.marker=9};
    done(ctx,&res);
}
bool will_dsync_submit_for(will_dsync_t *sync,const will_dsync_request_t *q,uint32_t wait_ms,will_dsync_done_t done,void *ctx) {
    assert(sync==&ds && !pending && pthread_equal(owner,pthread_self()) && wait_ms && wait_ms<=1000);
    ++submitted;accepted=*q;pending=done;pending_ctx=ctx;
    if(immediate)reply();
    return true;
}
bool will_dsync_detach(will_dsync_t *sync,void *ctx) {
    assert(sync==&ds && pthread_equal(owner,pthread_self()));
    if(pending_ctx!=ctx) return false;
    assert(pending); pending=NULL;pending_ctx=NULL;++detached;return true;
}
static bool pump(bool block,bool closing) {
    pthread_mutex_lock(&mu);
    while(head==tail && block && !completed)pthread_cond_wait(&cv,&mu);
    if(head==tail){pthread_mutex_unlock(&mu);return false;}
    unsigned i=head++%8;
    will_runtime_action_t run=actions[i].run;void *ctx=actions[i].ctx;
    pthread_mutex_unlock(&mu);run(closing?NULL:&r,ctx);return true;
}
static will_dsync_request_t request={.ref={.home=1,.object=2,.generation=3},
    .lane=0,.seq=1,.op=WILL_DSYNC_LOCK};
typedef struct {uint32_t timeout;will_status_t rc;will_dsync_result_t out;} trial_t;
static void *caller(void *ctx) {
    trial_t *trial=ctx;
    trial->rc=will_sync_call(&r,&request,trial->timeout,&trial->out);
    pthread_mutex_lock(&mu);completed=true;pthread_cond_signal(&cv);pthread_mutex_unlock(&mu);
    return NULL;
}
static pthread_t launch(trial_t *trial,unsigned timeout) {
    completed=false;trial->timeout=timeout;
    pthread_t app;assert(!pthread_create(&app,NULL,caller,trial));return app;
}
static void joined(pthread_t app) {assert(!pthread_join(app,NULL));}
int main(void) {
    owner=pthread_self();
    trial_t t;
    will_dsync_result_t out;
    assert(will_sync_call(&r,&request,1,&out)==WILL_ERR_INVALID);
    immediate=true;
    pthread_t app=launch(&t,1000);
    assert(pump(true,false));joined(app);
    assert(t.rc==WILL_OK&&t.out.status==WILL_DSYNC_GRANTED&&t.out.value==17);
    immediate=false;
    app=launch(&t,30);assert(pump(true,false));assert(pending);
    joined(app);assert(t.rc==WILL_ERR_TIMEOUT&&t.out.status==WILL_DSYNC_UNKNOWN);
    assert(pump(false,false)&&!pending&&detached==1);
    /* A late reply may beat detach: detached action still owns its context. */
    app=launch(&t,30);assert(pump(true,false));joined(app);reply();
    assert(t.rc==WILL_ERR_TIMEOUT&&t.out.status==WILL_DSYNC_UNKNOWN);
    assert(pump(false,false)&&detached==1);
    /* Deadline expires before even posting to the adapter: no mutation. */
    unsigned posted_before=submitted;
    app=launch(&t,20);joined(app);
    assert(t.rc==WILL_ERR_TIMEOUT&&t.out.status==WILL_DSYNC_UNKNOWN);
    assert(pump(false,false));assert(pump(false,false));assert(submitted==posted_before);
    /* Shutdown before start action: no adapter mutation, waiting app wakes. */
    unsigned before=submitted;
    app=launch(&t,1000);assert(pump(true,true));joined(app);
    assert(t.rc==WILL_ERR_CANCELLED&&submitted==before);
    fail_post=true;
    app=launch(&t,1000);joined(app);
    assert(t.rc==WILL_ERR_BUSY&&t.out.status==WILL_DSYNC_UNKNOWN&&submitted==before);
    assert(head==tail&&!pending);
    return 0;
}
