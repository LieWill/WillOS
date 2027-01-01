/* From repo root:
 * cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-pie -no-pie \
 *   -Ifirmware/components/will_common/include -Ifirmware/components/will_dsync/include \
 *   firmware/components/will_dsync/src/core.c tests/dsync_host/test_core.c -o /tmp/test-will-dsync-core
 * /tmp/test-will-dsync-core
 */
#include "willos/dsync/core.h"
#include <assert.h>
#include <stdio.h>

static const will_dsync_ref_t lock={.home=1,.object=1,.generation=17};
static const will_dsync_ref_t ev={.home=1,.object=2,.generation=19};
static unsigned emitted;
static uint8_t last_peer;
static uint64_t last_epoch;
static will_dsync_result_t last;
static void note(void *ctx,uint8_t peer,uint64_t epoch,const will_dsync_result_t *r) {
    assert(ctx==NULL);++emitted;last=*r;last_peer=peer;last_epoch=epoch;
}
static will_dsync_core_t *init(void){
    emitted=0;will_dsync_core_t *c=will_dsync_core_create(1,note,NULL);
    assert(c && will_dsync_core_define(c,lock,true) && will_dsync_core_define(c,ev,false));
    return c;
}
static will_dsync_result_t call(will_dsync_core_t *c,will_dsync_ref_t ref,
    uint8_t peer,uint64_t epoch,uint8_t lane,uint32_t seq,will_dsync_op_t op,uint64_t value,uint64_t marker){
    will_dsync_request_t r={.ref=ref,.lane=lane,.seq=seq,.op=op,.value=value,.marker=marker};
    return will_dsync_core_receive(c,peer,epoch,&r);
}
#define C(ref,p,e,l,n,op,v,m) call(c,ref,p,e,l,n,WILL_DSYNC_##op,v,m)
#define S(res,code) assert((res).status==WILL_DSYNC_##code)
static void fifo(void){
    will_dsync_core_t *c=init();uint64_t token;
    will_dsync_result_t g=C(lock,1,41,0,1,LOCK,0,0);S(g,GRANTED);token=g.value;assert(token && g.marker==0);
    S(C(lock,2,42,0,1,TRYLOCK,0,0),BUSY);
    S(C(lock,2,42,0,2,LOCK,0,0),QUEUED);
    S(C(lock,2,42,1,1,LOCK,0,0),QUEUED);
    S(C(lock,2,42,0,2,LOCK,0,0),QUEUED);
    S(C(lock,2,42,0,2,QUERY,0,0),QUEUED);
    S(C(lock,2,42,0,3,LOCK,0,0),UNKNOWN);
    S(C(lock,1,41,0,1,CANCEL,0,0),GRANTED);
    S(C(lock,1,41,0,2,UNLOCK,token,10),RELEASED);
    assert(emitted==1 && last_peer==2 && last_epoch==42 && last.lane==0);S(last,GRANTED);
    assert(last.value==token+1 && last.marker==10);
    S(C(lock,1,41,0,2,UNLOCK,token,10),RELEASED);assert(emitted==1);
    S(C(lock,1,41,0,1,QUERY,0,0),RETIRED);
    S(C(lock,2,42,0,2,QUERY,0,0),GRANTED);
    S(C(lock,2,42,0,3,UNLOCK,token,13),INVALID);
    S(C(lock,2,42,0,4,UNLOCK,token+1,9),INVALID);
    S(C(lock,2,42,0,5,UNLOCK,token+1,11),RELEASED);
    assert(emitted==2 && last.lane==1 && last.marker==11);S(last,GRANTED);
    S(C(lock,2,42,1,2,UNLOCK,last.value,11),RELEASED);
    will_dsync_core_destroy(c);
}
static void cancellation(void){
    will_dsync_core_t *c=init();
    S(C(lock,2,42,0,1,QUERY,0,0),UNKNOWN);
    S(C(lock,2,42,0,1,CANCEL,0,0),CANCELLED);
    S(C(lock,2,42,0,1,LOCK,0,0),CANCELLED);
    S(C(lock,2,42,0,1,QUERY,0,0),CANCELLED);
    S(C(lock,1,41,0,1,LOCK,0,0),GRANTED);
    S(C(lock,2,42,0,2,LOCK,0,0),QUEUED);
    S(C(lock,2,42,0,2,CANCEL,0,0),CANCELLED);
    S(C(lock,2,42,0,2,LOCK,0,0),CANCELLED);
    S(C(lock,1,41,0,2,UNLOCK,1,1),RELEASED);
    assert(!emitted);
    S(C(lock,2,42,0,3,LOCK,0,0),GRANTED);
    S(C(lock,2,42,0,3,CANCEL,0,0),GRANTED);
    S(C(lock,2,42,0,4,UNLOCK,2,1),RELEASED);
    will_dsync_core_destroy(c);
}
static void events(void){
    will_dsync_core_t *c=init();
    S(C(ev,2,42,0,1,WAIT_AFTER,0,0),QUEUED);
    S(C(ev,2,42,1,1,WAIT_AFTER,1,0),QUEUED);
    S(C(ev,1,41,0,1,SIGNAL,0,0),SIGNALLED);
    assert(emitted==1 && last_peer==2 && last.lane==0 && last.value==1); S(last,READY);
    S(C(ev,1,41,0,1,SIGNAL,0,0),SIGNALLED);assert(emitted==1);
    S(C(ev,1,41,0,1,WAIT_AFTER,0,0),INVALID);
    S(C(ev,1,41,0,2,SIGNAL,0,0),SIGNALLED);assert(emitted==2 && last.lane==1 && last.value==2);
    assert(C(ev,2,42,0,1,QUERY,0,0).value==1); /* lost ready returns recorded version */
    will_dsync_result_t r=C(ev,2,42,0,2,WAIT_AFTER,1,0);S(r,READY);assert(r.value==2);
    S(C(ev,2,42,0,3,WAIT_AFTER,2,0),QUEUED);
    S(C(ev,2,42,0,3,CANCEL,0,0),CANCELLED);
    S(C(ev,1,41,0,3,SIGNAL,0,0),SIGNALLED);assert(emitted==2);
    will_dsync_core_destroy(c);
}
static void reboots(void){
    will_dsync_core_t *c=init();
    S(C(lock,1,41,0,1,LOCK,0,0),GRANTED);
    S(C(lock,1,99,0,1,UNLOCK,1,1),OWNERDEAD);
    S(C(lock,2,42,1,1,TRYLOCK,0,0),BUSY);
    S(C(lock,2,42,1,2,LOCK,0,0),QUEUED);
    assert(!will_dsync_core_define(c,lock,true));
    will_dsync_core_seal(c,lock);
    assert(emitted==1);S(last,OWNERDEAD);
    S(C(lock,1,41,0,1,QUERY,0,0),OWNERDEAD);
    S(C(lock,2,42,0,1,TRYLOCK,0,0),OWNERDEAD);
    assert(!will_dsync_core_define(c,lock,true));
    will_dsync_ref_t newer=lock;newer.generation++;
    assert(will_dsync_core_define(c,newer,true)); /* operator external fencing assumed */
    S(C(lock,1,41,0,1,QUERY,0,0),STALE);
    S(C(newer,2,42,0,1,LOCK,0,0),GRANTED);
    will_dsync_core_destroy(c);
    c=will_dsync_core_create(1,note,NULL);assert(c);
    S(C(newer,2,42,0,1,LOCK,0,0),STALE); /* no automatic recreation on boot */
    will_dsync_core_destroy(c);
}
static void capacity(void){
    will_dsync_core_t *c=init();
    S(C(lock,1,1,0,1,LOCK,0,0),GRANTED);
    for(unsigned p=1;p<=WILL_NODE_CAPACITY;p++)
        for(unsigned l=0;l<WILL_DSYNC_LANES;l++)
            if(p!=1 || l!=0)S(C(lock,p,p,l,1,LOCK,0,0),QUEUED);
    unsigned p=1,l=0;uint64_t token=1;
    for(unsigned n=1;n<WILL_NODE_CAPACITY*WILL_DSYNC_LANES;n++){
        S(C(lock,p,p,l,2,UNLOCK,token,n),RELEASED);
        if(++l==WILL_DSYNC_LANES){++p;l=0;}
        S(last,GRANTED);assert(last_peer==p && last.lane==l && last.marker==n);
        token=last.value;
    }
    S(C(lock,p,p,l,2,UNLOCK,token,99),RELEASED);
    assert(emitted==WILL_NODE_CAPACITY*WILL_DSYNC_LANES-1);
    will_dsync_core_destroy(c);
}
static void validation(void){
    will_dsync_core_t *c=init();
    S(C(lock,0,41,0,1,LOCK,0,0),INVALID);
    S(C(lock,1,0,0,1,LOCK,0,0),INVALID);
    S(C(lock,1,41,4,1,LOCK,0,0),INVALID);
    S(C(lock,1,41,0,2,LOCK,0,0),UNKNOWN);
    S(C(lock,1,41,0,1,LOCK,1,0),INVALID);
    S(C(lock,1,41,0,1,SIGNAL,0,0),INVALID);
    S(C(lock,1,41,0,1,LOCK,0,0),GRANTED);
    S(C(lock,1,41,0,1,TRYLOCK,0,0),INVALID);
    S(C(lock,1,41,0,1,QUERY,0,0),GRANTED);
    S(C(lock,1,41,0,2,LOCK,0,0),INVALID);
    S(C(lock,1,41,0,2,UNLOCK,1,0),RELEASED);
    will_dsync_core_destroy(c);
}
/* Every permutation of two repeated requests, cancel and holder release
 * must either give exactly one stable fencing token or cancel permanently. */
static void all_reorders(void){
    unsigned count=0;
    for(unsigned a=0;a<4;a++)
    for(unsigned b=0;b<4;b++)if(b!=a)
    for(unsigned d=0;d<4;d++)if(d!=a && d!=b)
    for(unsigned e=0;e<4;e++)if(e!=a && e!=b && e!=d){
        will_dsync_core_t *c=init();
        const unsigned order[]={a,b,d,e};
        S(C(lock,1,41,0,1,LOCK,0,0),GRANTED);
        for(unsigned i=0;i<4;i++){
            if(order[i]==2)(void)C(lock,2,42,0,1,CANCEL,0,0);
            else if(order[i]==3)S(C(lock,1,41,0,2,UNLOCK,1,5),RELEASED);
            else (void)C(lock,2,42,0,1,LOCK,0,0);
        }
        will_dsync_result_t final=C(lock,2,42,0,1,QUERY,0,0);
        if(final.status==WILL_DSYNC_GRANTED){
            assert(final.value==2 && final.marker==5);
            S(C(lock,2,42,0,1,CANCEL,0,0),GRANTED);
            S(C(lock,1,41,1,1,TRYLOCK,0,0),BUSY);
            S(C(lock,2,42,0,2,UNLOCK,2,6),RELEASED);
        }else{
            S(final,CANCELLED);
            S(C(lock,2,42,0,1,LOCK,0,0),CANCELLED);
            S(C(lock,1,41,1,1,TRYLOCK,0,0),GRANTED);
        }
        will_dsync_core_destroy(c);++count;
    }
    assert(count==24);
}
int main(void){fifo();cancellation();events();reboots();capacity();validation();all_reorders();puts("dsync core: seven groups PASS");}
