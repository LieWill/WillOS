#include "willos/dsync/dsync.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* Explicit wire version and integer widths. No native pointers/padding are
 * transmitted. SOURCE epoch is authenticated by WCP independently, then
 * bound to the original operation by the echoed client epoch in the reply. */
#ifdef WILL_DSYNC_TEST
extern bool will_dsync_test_drop_result(const will_dsync_result_t *);
extern void will_dsync_test_commit(const will_dsync_result_t *);
extern void will_dsync_test_received(const will_dsync_result_t *);
#endif

enum { SYNC_BYTES = 44, SYNC_CLIENT_SLOTS = 16, SYNC_RETRY_MS = 250, SYNC_DEFAULT_WAIT_MS = 30000 };
typedef struct {
    bool used, requested_ack;
    uint64_t peer_epoch, due, expires;
    uint32_t ticket;
    will_dsync_request_t request;
    will_dsync_done_t done;
    void *ctx;
} pending_t;
struct will_dsync {
    will_wcp_t *w;
    will_dsync_core_t *core;
    uint8_t local;
    uint64_t epoch;
    bool closing, short_ack;
    will_dsync_short_ack_stats_t ack_stats;
    pending_t pending[SYNC_CLIENT_SLOTS];
};

static bool ref_equals(will_dsync_ref_t a, will_dsync_ref_t b) {
    return a.home == b.home && a.object == b.object && a.generation == b.generation;
}
static bool valid_ref(will_dsync_ref_t ref, uint8_t lane, uint32_t seq) {
    return ref.home && ref.home <= WILL_WCP_MAX_NODES && ref.object && ref.generation && lane < WILL_DSYNC_LANES && seq;
}
static bool valid_op(unsigned op) {
    switch (op) {
    case WILL_DSYNC_SIGNAL: case WILL_DSYNC_WAIT_AFTER: case WILL_DSYNC_LOCK:
    case WILL_DSYNC_TRYLOCK: case WILL_DSYNC_UNLOCK: case WILL_DSYNC_QUERY:
    case WILL_DSYNC_CANCEL: return true;
    default: return false;
    }
}
static bool valid_status(unsigned status) {
    switch (status) {
    case WILL_DSYNC_READY: case WILL_DSYNC_SIGNALLED: case WILL_DSYNC_GRANTED:
    case WILL_DSYNC_RELEASED: case WILL_DSYNC_QUEUED: case WILL_DSYNC_BUSY:
    case WILL_DSYNC_CANCELLED: case WILL_DSYNC_STALE: case WILL_DSYNC_UNKNOWN:
    case WILL_DSYNC_OWNERDEAD: case WILL_DSYNC_INVALID: case WILL_DSYNC_RETIRED:
        return true;
    default: return false;
    }
}
/* A committed result can close only its own recognized operation. QUERY and
 * CANCEL interrogate the existing ledger and may legitimately observe any
 * committed result. A CANCELLED tombstone is authoritative for the original
 * operation as well. Non-definitive errors never prove ticket completion. */
static bool definitive(will_dsync_op_t op, will_dsync_status_t status) {
    if (status==WILL_DSYNC_CANCELLED) return true;
    if (op==WILL_DSYNC_QUERY || op==WILL_DSYNC_CANCEL)
        return status==WILL_DSYNC_SIGNALLED || status==WILL_DSYNC_READY ||
               status==WILL_DSYNC_GRANTED || status==WILL_DSYNC_RELEASED ||
               status==WILL_DSYNC_BUSY;
    switch (op) {
    case WILL_DSYNC_SIGNAL: return status==WILL_DSYNC_SIGNALLED;
    case WILL_DSYNC_WAIT_AFTER: return status==WILL_DSYNC_READY;
    case WILL_DSYNC_LOCK: return status==WILL_DSYNC_GRANTED;
    case WILL_DSYNC_TRYLOCK: return status==WILL_DSYNC_GRANTED || status==WILL_DSYNC_BUSY;
    case WILL_DSYNC_UNLOCK: return status==WILL_DSYNC_RELEASED;
    default: return false;
    }
}
static bool result_compatible(will_dsync_op_t op,will_dsync_status_t status) {
    return definitive(op,status) || status==WILL_DSYNC_UNKNOWN ||
           status==WILL_DSYNC_INVALID || status==WILL_DSYNC_STALE ||
           status==WILL_DSYNC_RETIRED || status==WILL_DSYNC_OWNERDEAD ||
           status==WILL_DSYNC_QUEUED;
}
static bool result_values(const will_dsync_request_t *q,const will_dsync_result_t *r) {
    switch (r->status) {
    case WILL_DSYNC_SIGNALLED:
        return r->value && !r->marker;
    case WILL_DSYNC_READY:
        return r->value && !r->marker &&
            (q->op!=WILL_DSYNC_WAIT_AFTER || r->value>q->value);
    case WILL_DSYNC_GRANTED:
        return r->value!=0;
    case WILL_DSYNC_RELEASED:
        return r->value && (q->op!=WILL_DSYNC_UNLOCK ||
            (r->value==q->value && r->marker==q->marker));
    default:
        return !r->value && !r->marker;
    }
}
static void encode(uint8_t data[SYNC_BYTES], unsigned op, will_dsync_ref_t ref,
                   uint8_t lane, uint32_t seq, uint64_t epoch, uint64_t value,
                   uint64_t marker) {
    memset(data, 0, SYNC_BYTES);
    data[0] = 1; data[1] = (uint8_t)op; data[2] = ref.home; data[3] = lane;
    will_wcp_write_le(data + 4, ref.object, 2);
    will_wcp_write_le(data + 8, ref.generation, 8);
    will_wcp_write_le(data + 16, seq, 4);
    will_wcp_write_le(data + 20, epoch, 8);
    will_wcp_write_le(data + 28, value, 8);
    will_wcp_write_le(data + 36, marker, 8);
}
static bool decode(const will_wcp_message_t *m, will_dsync_ref_t *ref,
                   uint8_t *lane, uint32_t *seq, uint64_t *epoch,
                   uint64_t *value, uint64_t *marker) {
    if (!m || m->length != SYNC_BYTES || !m->data || m->data[0] != 1)
        return false;
    const uint8_t *d = m->data;
    *ref = (will_dsync_ref_t){ .home=d[2], .object=(uint16_t)will_wcp_read_le(d+4,2),
                              .generation=will_wcp_read_le(d+8,8) };
    *lane=d[3]; *seq=(uint32_t)will_wcp_read_le(d+16,4);
    *epoch=will_wcp_read_le(d+20,8); *value=will_wcp_read_le(d+28,8);
    *marker=will_wcp_read_le(d+36,8);
    return *epoch && m->transaction == *seq && valid_ref(*ref,*lane,*seq);
}
static bool peer_status(will_dsync_t *s, uint8_t peer, will_wcp_node_status_t *status) {
    return will_wcp_secure(s->w) && will_wcp_node_status(s->w,peer,status);
}
static bool single_frame(will_dsync_t *s,uint8_t peer) {
    will_wcp_peer_limits_t lim;
    return will_wcp_peer_limits(s->w,peer,&lim) && lim.secure && lim.single_payload>=SYNC_BYTES;
}
static pending_t *find(will_dsync_t *s, will_dsync_ref_t ref, uint8_t lane, uint32_t seq) {
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i) {
        pending_t *p=&s->pending[i];
        if (p->used && p->request.lane==lane && p->request.seq==seq &&
            ref_equals(p->request.ref,ref)) return p;
    }
    return NULL;
}
static void finish(will_dsync_t *s, pending_t *p, const will_dsync_result_t *result) {
    will_dsync_done_t done=p->done; void *ctx=p->ctx; uint32_t ticket=p->ticket;
    memset(p,0,sizeof(*p));
    /* Ticket storage never points to the client slot. Cancellation here is
     * only of a local transmission, NEVER a cancellation of the operation. */
    if (ticket && will_wcp_ticket_pending(s->w,ticket)) (void)will_wcp_cancel(s->w,ticket);
    if (done) done(ctx,result);
}
static void unknown(will_dsync_t *s, pending_t *p) {
    will_dsync_result_t r={.ref=p->request.ref,.lane=p->request.lane,
        .seq=p->request.seq,.status=WILL_DSYNC_UNKNOWN};
    finish(s,p,&r);
}
static uint64_t after_ms(uint64_t now, uint32_t delay) {
    return UINT64_MAX-now<delay ? UINT64_MAX : now+delay;
}
static void deliver(will_dsync_t *s, uint8_t home, uint64_t epoch,
                    const will_dsync_result_t *r,unsigned echoed_op) {
    pending_t *p=find(s,r->ref,r->lane,r->seq);
    if (!p || p->request.ref.home!=home || p->peer_epoch!=epoch) return;
    if (will_wcp_now_ms(s->w)>=p->expires) {unknown(s,p);return;}
    if (!result_compatible(p->request.op,r->status) || !result_values(&p->request,r)) return;
    if (echoed_op && (!p->requested_ack || echoed_op!=(unsigned)p->request.op ||
                      !definitive(p->request.op,r->status))) return;
    if (r->status==WILL_DSYNC_QUEUED) return; /* no result callback yet */
    if (echoed_op && p->ticket && will_wcp_ticket_pending(s->w,p->ticket) &&
        will_wcp_confirm(s->w,p->ticket)) ++s->ack_stats.confirmed;
#ifdef WILL_DSYNC_TEST
    will_dsync_test_received(r);
#endif
    finish(s,p,r);
}

/* A queued response is opportunistic. If WCP is congested, or reliable
 * delivery exhausts retries, the original requester repeats the operation
 * identity. The home ledger provides the authoritative result, not another
 * execution. No extra ACK-suppression contract with older firmware. */
static bool send_result(will_dsync_t *s,uint8_t peer,uint64_t epoch,
                        const will_dsync_result_t *r,unsigned echoed_op) {
    if (s->closing) return false;
#ifdef WILL_DSYNC_TEST
    if (r->status!=WILL_DSYNC_QUEUED) will_dsync_test_commit(r);
#endif
    if (peer==s->local) {
        if (epoch==s->epoch) deliver(s,s->local,epoch,r,0);
        return false;
    }
    will_wcp_node_status_t st;
    if (!peer_status(s,peer,&st) || !st.online || st.epoch!=epoch) return false;
#ifdef WILL_DSYNC_TEST
    if (will_dsync_test_drop_result(r)) return false;
#endif
    uint8_t wire[SYNC_BYTES];
    encode(wire,r->status,r->ref,r->lane,r->seq,epoch,r->value,r->marker);
    wire[7]=(uint8_t)echoed_op;
    will_wcp_options_t opt={WILL_WCP_P0,true,r->seq};
    return will_wcp_send(s->w,peer,WILL_WCP_SYNC_RESULT,wire,sizeof(wire),&opt,NULL,NULL,NULL)==WILL_WCP_OK;
}
/* Deferred push cannot serve as an immediate receipt for another operation. */
static void emit(void *ctx, uint8_t peer, uint64_t epoch, const will_dsync_result_t *r) {
    (void)send_result(ctx,peer,epoch,r,0);
}
/* WCP has already validated the frame and current source/target epochs;
 * double check the semantic source identity and wire epoch here. */
static bool receive(will_wcp_t *w, const will_wcp_message_t *m, void *ctx) {
    will_dsync_t *s=ctx;
    if (s->closing || w!=s->w || !will_wcp_secure(w)) return false;
    will_dsync_ref_t ref; uint8_t lane; uint32_t seq; uint64_t epoch,value,marker;
    if (!decode(m,&ref,&lane,&seq,&epoch,&value,&marker)) return false;
    will_wcp_node_status_t st;
    if (!peer_status(s,m->peer,&st) || !st.online || !st.epoch) return false;
    if (m->type==WILL_WCP_SYNC_OP) {
        if (ref.home!=s->local || epoch!=st.epoch || !valid_op(m->data[1]) ||
            (m->data[6] & ~1u) || m->data[7]) return false;
        will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,
            .op=(will_dsync_op_t)m->data[1],.value=value,.marker=marker};
        will_dsync_result_t r=will_dsync_core_receive(s->core,m->peer,epoch,&q);
        unsigned echoed_op=0;
        if (s->short_ack && (m->data[6]&1u) && definitive(q.op,r.status) &&
            single_frame(s,m->peer)) echoed_op=q.op;
        if (send_result(s,m->peer,epoch,&r,echoed_op) && echoed_op) {
            will_wcp_response_queued(w);
            ++s->ack_stats.suppressed;
        }
        return true;
    }
    if (m->type!=WILL_WCP_SYNC_RESULT || m->peer!=ref.home || epoch!=s->epoch ||
        !valid_status(m->data[1]) || m->data[6] ||
        (m->data[7] && !valid_op(m->data[7]))) return false;
    will_dsync_result_t r={.ref=ref,.lane=lane,.seq=seq,
        .status=(will_dsync_status_t)m->data[1],.value=value,.marker=marker};
    deliver(s,m->peer,st.epoch,&r,m->data[7]);
    return true;
}
will_dsync_t *will_dsync_open(will_wcp_t *w) {
    if (!will_wcp_secure(w) || !will_wcp_local_id(w) || !will_wcp_epoch(w)) return NULL;
    will_dsync_t *s=calloc(1,sizeof(*s));
    if (!s) return NULL;
    s->w=w;s->local=will_wcp_local_id(w);s->epoch=will_wcp_epoch(w);
    s->core=will_dsync_core_create(s->local,emit,s);
    if (!s->core || !will_wcp_register(w,WILL_WCP_SYNC_OP,receive,s)) goto fail;
    if (!will_wcp_register(w,WILL_WCP_SYNC_RESULT,receive,s)) {
        will_wcp_register(w,WILL_WCP_SYNC_OP,NULL,NULL);
        goto fail;
    }
    return s;
fail:
    if (s->core) will_dsync_core_destroy(s->core);
    free(s);return NULL;
}
void will_dsync_close(will_dsync_t *s) {
    if (!s) return;
    s->closing=true;
    (void)will_wcp_register(s->w,WILL_WCP_SYNC_OP,NULL,NULL);
    (void)will_wcp_register(s->w,WILL_WCP_SYNC_RESULT,NULL,NULL);
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i)
        if (s->pending[i].used) unknown(s,&s->pending[i]);
    will_dsync_core_destroy(s->core);free(s);
}
bool will_dsync_define(will_dsync_t *s, will_dsync_ref_t ref, bool mutex) {
    return s && !s->closing && will_dsync_core_define(s->core,ref,mutex);
}
void will_dsync_seal(will_dsync_t *s, will_dsync_ref_t ref) {
    if (s && !s->closing) will_dsync_core_seal(s->core,ref);
}
void will_dsync_short_ack(will_dsync_t *s,bool enabled) {
    if (s && !s->closing) s->short_ack=enabled;
}
void will_dsync_short_ack_stats(const will_dsync_t *s,will_dsync_short_ack_stats_t *out) {
    if (out) *out=s ? s->ack_stats : (will_dsync_short_ack_stats_t){0};
}
static void attempt(will_dsync_t *s,pending_t *p,uint64_t now) {
    if (now>=p->expires) {unknown(s,p);return;}
    p->due=after_ms(now,SYNC_RETRY_MS);
    if (p->request.ref.home==s->local) {
        will_dsync_request_t copy=p->request;
        will_dsync_result_t r=will_dsync_core_receive(s->core,s->local,s->epoch,&copy);
        emit(s,s->local,s->epoch,&r);return;
    }
    if (p->ticket && will_wcp_ticket_pending(s->w,p->ticket)) return;
    will_wcp_node_status_t st;
    if (!peer_status(s,p->request.ref.home,&st)) {unknown(s,p);return;}
    if (st.epoch && st.epoch!=p->peer_epoch) {unknown(s,p);return;}
    if (!st.online || st.epoch!=p->peer_epoch) return;
    uint8_t wire[SYNC_BYTES];
    will_dsync_request_t *q=&p->request;
    encode(wire,q->op,q->ref,q->lane,q->seq,s->epoch,q->value,q->marker);
    will_wcp_options_t opt={WILL_WCP_P0,true,q->seq};
    p->ticket=0;
    p->requested_ack=s->short_ack && single_frame(s,q->ref.home);
    if (p->requested_ack) wire[6]=1;
    (void)will_wcp_send(s->w,q->ref.home,WILL_WCP_SYNC_OP,wire,sizeof(wire),&opt,NULL,NULL,&p->ticket);
}
bool will_dsync_submit_for(will_dsync_t *s,const will_dsync_request_t *q,
                           uint32_t wait_ms,will_dsync_done_t done,void *ctx) {
    if (!s || s->closing || !q || !done || !wait_ms || !valid_ref(q->ref,q->lane,q->seq) ||
        !valid_op(q->op)) return false;
    /* Prevent competing local continuations on the same logical lane.
     * To query/cancel a waiting op, explicitly detach its previous callback. */
    pending_t *p=NULL;
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i) {
        pending_t *x=&s->pending[i];
        if (x->used && x->request.lane==q->lane && ref_equals(x->request.ref,q->ref))
            return false;
        if (!x->used && !p) p=x;
    }
    if (!p) return false;
    uint64_t ep=s->epoch;
    if (q->ref.home!=s->local) {
        will_wcp_node_status_t st;
        if (!peer_status(s,q->ref.home,&st) || !st.online || !st.epoch) return false;
        ep=st.epoch;
    }
    uint64_t now=will_wcp_now_ms(s->w);
    *p=(pending_t){.used=true,.peer_epoch=ep,.request=*q,.done=done,.ctx=ctx,
                   .expires=after_ms(now,wait_ms)};
    attempt(s,p,now);
    return true;
}
bool will_dsync_submit(will_dsync_t *s,const will_dsync_request_t *q,
                       will_dsync_done_t done,void *ctx) {
    return will_dsync_submit_for(s,q,SYNC_DEFAULT_WAIT_MS,done,ctx);
}
bool will_dsync_detach(will_dsync_t *s,void *ctx) {
    if (!s || !ctx) return false;
    bool found=false;
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i) {
        pending_t *p=&s->pending[i];
        if (p->used && p->ctx==ctx) {
            /* Stop retries only. An already-transmitted grant remains unknown. */
            uint32_t ticket=p->ticket;memset(p,0,sizeof(*p));found=true;
            if (ticket && will_wcp_ticket_pending(s->w,ticket)) (void)will_wcp_cancel(s->w,ticket);
        }
    }
    return found;
}
void will_dsync_poll(will_dsync_t *s) {
    if (!s || s->closing) return;
    uint64_t now=will_wcp_now_ms(s->w);
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i) {
        pending_t *p=&s->pending[i];
        if (!p->used) continue;
        if (p->expires<=now) unknown(s,p);
        else if (p->due<=now) attempt(s,p,now);
    }
}
uint64_t will_dsync_deadline_ms(const will_dsync_t *s) {
    uint64_t due=UINT64_MAX;
    if (!s) return due;
    for (unsigned i=0;i<SYNC_CLIENT_SLOTS;++i) {
        const pending_t *p=&s->pending[i];
        if (!p->used) continue;
        if (p->due<due) due=p->due;
        if (p->expires<due) due=p->expires;
    }
    return due;
}
