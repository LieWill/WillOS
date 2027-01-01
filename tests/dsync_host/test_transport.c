/* An adapter-level deterministic host model; real WCP security, radio and
 * scheduling remain covered separately by WCP regression / two-board test.
 * The stub represents only authenticated delivery of application messages. */
#include "willos/dsync/dsync.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct will_wcp {
    uint8_t id;
    uint64_t epoch,now;
    bool online;
    will_wcp_handler_t fn[WILL_WCP_TYPE_COUNT];
    void *ctx[WILL_WCP_TYPE_COUNT];
};
static will_wcp_t nodes[3];
typedef struct { uint8_t src,dst;will_wcp_type_t type;uint32_t seq,ticket;uint8_t bytes[44]; } frame_t;
static frame_t frames[128];
static unsigned head,tail;
static bool drop,spoof,mismatch_echo,bad_value,suppressed_now,reject_send;
static bool pending_tickets[512];
static uint32_t ticket;
uint8_t will_wcp_local_id(const will_wcp_t *w){return w->id;}
uint64_t will_wcp_epoch(const will_wcp_t *w){return w->epoch;}
bool will_wcp_secure(const will_wcp_t *w){return w && w->id;}
uint64_t will_wcp_now_ms(const will_wcp_t *w){return w->now;}
bool will_wcp_register(will_wcp_t *w,will_wcp_type_t type,will_wcp_handler_t f,void *ctx){
    if (f && w->fn[type]) return false;
    w->fn[type]=f;w->ctx[type]=ctx;return true;
}
bool will_wcp_node_status(const will_wcp_t *w,uint8_t peer,will_wcp_node_status_t *o){
    if (!peer || peer>2 || peer==w->id) return false;
    *o=(will_wcp_node_status_t){.online=nodes[peer].online,.epoch=nodes[peer].epoch};return true;
}
bool will_wcp_ticket_pending(const will_wcp_t *w,uint32_t t){(void)w;return t<512 && pending_tickets[t];}
bool will_wcp_cancel(will_wcp_t *w,uint32_t t){(void)w;pending_tickets[t]=false;return true;}
bool will_wcp_confirm(will_wcp_t *w,uint32_t t){return will_wcp_cancel(w,t);}
void will_wcp_response_queued(will_wcp_t *w){(void)w;suppressed_now=true;}
bool will_wcp_peer_limits(const will_wcp_t *w,uint8_t p,will_wcp_peer_limits_t *lim){
    (void)w;(void)p;*lim=(will_wcp_peer_limits_t){.secure=true,.single_payload=1200};return true;
}
uint64_t will_wcp_read_le(const uint8_t *b,unsigned n){
    uint64_t v=0;for(unsigned i=0;i<n;++i)v|=(uint64_t)b[i]<<(8*i);
    return v;
}
void will_wcp_write_le(uint8_t *b,uint64_t v,unsigned n){
    for(unsigned i=0;i<n;++i)b[i]=(uint8_t)(v>>(8*i));
}
will_wcp_status_t will_wcp_send(will_wcp_t *w,uint8_t dst,will_wcp_type_t type,
    const void *data,size_t n,const will_wcp_options_t *o,will_wcp_complete_t done,void *ctx,uint32_t *t){
    (void)ctx;assert(!done && n==44 && o->reliable && o->priority==WILL_WCP_P0 && tail<128);
    if (reject_send && type==WILL_WCP_SYNC_RESULT){reject_send=false;return WILL_WCP_BUSY;}
    assert(ticket<511);uint32_t allocated=++ticket;
    if(t){*t=allocated;pending_tickets[allocated]=true;}
    frame_t *f=&frames[tail++];*f=(frame_t){.src=w->id,.dst=dst,.type=type,.seq=o->transaction,.ticket=allocated};
    memcpy(f->bytes,data,n);return WILL_WCP_OK;
}
static void pump(void){
    while(head<tail){
        frame_t x=frames[head++];will_wcp_t *dst=&nodes[x.dst];
        if(drop && x.type==WILL_WCP_SYNC_RESULT){drop=false;continue;}
        if(spoof && x.type==WILL_WCP_SYNC_RESULT){spoof=false;x.bytes[20]^=1;}
        if(mismatch_echo && x.type==WILL_WCP_SYNC_RESULT){
            mismatch_echo=false;x.bytes[7]=WILL_DSYNC_WAIT_AFTER;
        }
        if(bad_value && x.type==WILL_WCP_SYNC_RESULT){bad_value=false;memset(x.bytes+28,0,8);}
        suppressed_now=false;
        will_wcp_message_t m={.peer=x.src,.type=x.type,.transaction=x.seq,
            .data=x.bytes,.length=sizeof(x.bytes)};
        if(dst->fn[x.type])dst->fn[x.type](dst,&m,dst->ctx[x.type]);
        if (!suppressed_now) pending_tickets[x.ticket]=false;
    }
    head=tail=0;
}
typedef struct {unsigned calls;will_dsync_result_t result;} capture_t;
static void done(void *ctx,const will_dsync_result_t *r){
    capture_t *c=ctx;++c->calls;c->result=*r;
}
static bool send(will_dsync_t *s,will_dsync_ref_t ref,uint32_t n,unsigned lane,will_dsync_op_t op,uint64_t value,capture_t *c){
    will_dsync_request_t q={.ref=ref,.lane=lane,.seq=n,.op=op,.value=value};
    return will_dsync_submit(s,&q,done,c);
}
int main(void){
    nodes[1]=(will_wcp_t){.id=1,.epoch=4,.online=true};
    nodes[2]=(will_wcp_t){.id=2,.epoch=7,.online=true};
    will_dsync_t *a=will_dsync_open(&nodes[1]),*b=will_dsync_open(&nodes[2]);assert(a&&b);
    will_dsync_ref_t e={.home=1,.object=1,.generation=7};
    will_dsync_ref_t m={.home=1,.object=2,.generation=9};
    assert(will_dsync_define(a,e,false) && will_dsync_define(a,m,true));
    capture_t wait={0},signal={0},lock={0},trylock={0};
    assert(send(b,e,1,0,WILL_DSYNC_WAIT_AFTER,0,&wait));pump();assert(!wait.calls);
    assert(send(a,e,1,0,WILL_DSYNC_SIGNAL,0,&signal));pump();
    assert(wait.calls==1 && wait.result.status==WILL_DSYNC_READY && wait.result.value==1);
    assert(signal.calls==1 && signal.result.status==WILL_DSYNC_SIGNALLED);
    /* Whole grant reply lost: repeat same identity and retain original token. */
    drop=true;assert(send(b,m,1,0,WILL_DSYNC_LOCK,0,&lock));pump();assert(!lock.calls);
    assert(send(a,m,1,0,WILL_DSYNC_TRYLOCK,0,&trylock));
    assert(trylock.calls==1 && trylock.result.status==WILL_DSYNC_BUSY);
    assert(will_dsync_deadline_ms(b)==250);nodes[2].now=250;will_dsync_poll(b);pump();
    assert(lock.calls==1 && lock.result.status==WILL_DSYNC_GRANTED && lock.result.value==1);
    /* Deliberately detach, then query. Wrong echoed client epoch cannot
     * complete a caller; same identity resolves once the legitimate reply arrives. */
    capture_t u={0};spoof=true;
    assert(send(b,m,1,0,WILL_DSYNC_QUERY,0,&u));pump();assert(!u.calls);
    assert(will_dsync_detach(b,&u));assert(!will_dsync_detach(b,&u));
    assert(send(b,m,1,0,WILL_DSYNC_QUERY,0,&u));pump();assert(u.calls==1 && u.result.value==1);
    /* Expiry before the next ordinary retry frees the callback slot without
     * releasing a remote grant: a subsequent same-seq query gets the old token. */
    will_dsync_ref_t exp={.home=1,.object=3,.generation=11};
    assert(will_dsync_define(a,exp,true));
    will_dsync_request_t eq={.ref=exp,.lane=1,.seq=1,.op=WILL_DSYNC_LOCK};
    capture_t expired={0};drop=true;
    assert(will_dsync_submit_for(b,&eq,10,done,&expired));pump();
    assert(!expired.calls && will_dsync_deadline_ms(b)==260);
    nodes[2].now=260;will_dsync_poll(b);
    assert(expired.calls==1 && expired.result.status==WILL_DSYNC_UNKNOWN);
    assert(will_dsync_deadline_ms(b)==UINT64_MAX && !will_dsync_detach(b,&expired));
    capture_t recovered={0};
    assert(send(b,exp,1,1,WILL_DSYNC_QUERY,0,&recovered));pump();
    assert(recovered.calls==1 && recovered.result.status==WILL_DSYNC_GRANTED && recovered.result.value==1);
    /* Both opt in, but one-sided opt-in falls back to explicit ACK. */
    will_dsync_ref_t optref={.home=1,.object=4,.generation=13};
    assert(will_dsync_define(a,optref,false));
    will_dsync_short_ack(b,true);
    capture_t explicit_ack={0};assert(send(b,optref,1,0,WILL_DSYNC_SIGNAL,0,&explicit_ack));pump();
    assert(explicit_ack.calls==1 && explicit_ack.result.value==1);
    will_dsync_short_ack_stats_t aa,bb;
    will_dsync_short_ack_stats(a,&aa);will_dsync_short_ack_stats(b,&bb);
    assert(!aa.suppressed && !bb.confirmed);
    will_dsync_short_ack(a,true);
    capture_t combined={0};assert(send(b,optref,2,0,WILL_DSYNC_SIGNAL,0,&combined));pump();
    assert(combined.calls==1 && combined.result.value==2);
    will_dsync_short_ack_stats(a,&aa);will_dsync_short_ack_stats(b,&bb);
    assert(aa.suppressed==1 && bb.confirmed==1);
    /* Whole business response lost after enqueue. Retire the outstanding
     * request as simulated transport-level timeout/duplicate ACK, then retry
     * identical seq; no second SIGNAL is committed. */
    capture_t lost_combined={0};drop=true;
    assert(send(b,optref,3,0,WILL_DSYNC_SIGNAL,0,&lost_combined));uint32_t lost_ticket=ticket;pump();
    assert(!lost_combined.calls && pending_tickets[lost_ticket]);
    pending_tickets[lost_ticket]=false;nodes[2].now+=250;will_dsync_poll(b);pump();
    assert(lost_combined.calls==1 && lost_combined.result.value==3);
    will_dsync_short_ack_stats(a,&aa);will_dsync_short_ack_stats(b,&bb);
    assert(aa.suppressed==3 && bb.confirmed==2);
    /* Authenticated but wrong echoed op cannot complete an unrelated ticket. */
    capture_t mismatch={0};mismatch_echo=true;
    assert(send(b,optref,4,0,WILL_DSYNC_SIGNAL,0,&mismatch));lost_ticket=ticket;pump();
    assert(!mismatch.calls && pending_tickets[lost_ticket]);
    will_dsync_short_ack_stats(b,&bb);assert(bb.confirmed==2);
    pending_tickets[lost_ticket]=false;nodes[2].now+=250;will_dsync_poll(b);pump();
    assert(mismatch.calls==1 && mismatch.result.value==4);
    capture_t invalid_value={0};bad_value=true;
    assert(send(b,optref,5,0,WILL_DSYNC_SIGNAL,0,&invalid_value));lost_ticket=ticket;pump();
    assert(!invalid_value.calls && pending_tickets[lost_ticket]);
    will_dsync_short_ack_stats(b,&bb);assert(bb.confirmed==3);
    pending_tickets[lost_ticket]=false;nodes[2].now+=250;will_dsync_poll(b);pump();
    assert(invalid_value.calls==1 && invalid_value.result.value==5);
    /* Response queue BUSY cannot suppress the independent request ACK. */
    capture_t busy={0};reject_send=true;
    assert(send(b,optref,6,0,WILL_DSYNC_SIGNAL,0,&busy));lost_ticket=ticket;pump();
    assert(!busy.calls && !pending_tickets[lost_ticket]);
    will_dsync_short_ack_stats(a,&aa);assert(aa.suppressed==7);
    nodes[2].now+=250;will_dsync_poll(b);pump();
    assert(busy.calls==1 && busy.result.value==6);
    /* The initial WAIT is queued, later push must use explicit ACK. */
    capture_t deferred={0},future={0};assert(send(b,optref,1,1,WILL_DSYNC_WAIT_AFTER,6,&deferred));pump();
    assert(!deferred.calls);will_dsync_short_ack_stats(a,&aa);assert(aa.suppressed==8);
    assert(send(a,optref,1,0,WILL_DSYNC_SIGNAL,0,&future));pump();
    assert(future.calls==1 && deferred.calls==1 && deferred.result.value==7);
    will_dsync_short_ack_stats(a,&aa);will_dsync_short_ack_stats(b,&bb);
    assert(aa.suppressed==8 && bb.confirmed==5);
    capture_t waiting={0};assert(send(a,m,2,0,WILL_DSYNC_LOCK,0,&waiting));assert(!waiting.calls);
    /* Client knows home changed session: in-flight result is UNKNOWN, never a grant. */
    capture_t suspect={0};assert(send(b,m,2,0,WILL_DSYNC_UNLOCK,1,&suspect));
    pending_tickets[ticket]=false;nodes[1].epoch=5;nodes[2].now+=250;will_dsync_poll(b);assert(suspect.calls==1 && suspect.result.status==WILL_DSYNC_UNKNOWN);
    /* Don't route queued old requests into a mock reboot; close clears outstanding waiters. */
    head=tail=0;will_dsync_close(b);will_dsync_close(a);
    assert(waiting.calls==1 && waiting.result.status==WILL_DSYNC_UNKNOWN);
    puts("PASS dsync transport: queued event, lost grant, contention, detach/query, bounded expiry, opt-in ACK, epoch and close");
}
