#include "willos/dsync/core.h"
#include <stdlib.h>
#include <string.h>

enum { CLIENTS = WILL_NODE_CAPACITY * WILL_DSYNC_LANES, NO_CLIENT = UINT8_MAX };
_Static_assert(CLIENTS < NO_CLIENT, "client index width");
typedef struct {
    uint64_t epoch, value, marker; /* original request */
    uint64_t result_value, result_marker;
    uint32_t seq;
    uint8_t op, status;
} client_t;
typedef struct {
    will_dsync_ref_t ref;
    bool used, mutex, sealed;
    uint8_t holder, qcount, queue[CLIENTS];
    uint64_t version, marker; /* event sequence or monotonic grant token */
    client_t clients[CLIENTS];
} object_t;
struct will_dsync_core {
    uint8_t local;
    will_dsync_emit_t emit;
    void *ctx;
    object_t objects[WILL_DSYNC_OBJECTS];
};
static bool equal(will_dsync_ref_t a,will_dsync_ref_t b) {
    return a.home==b.home && a.object==b.object && a.generation==b.generation;
}
static object_t *lookup(will_dsync_core_t *s,will_dsync_ref_t ref) {
    if (!s || ref.home!=s->local || !ref.object || !ref.generation) return NULL;
    for (unsigned i=0;i<WILL_DSYNC_OBJECTS;++i)
        if(s->objects[i].used && s->objects[i].ref.object==ref.object) return &s->objects[i];
    return NULL;
}
static will_dsync_result_t result(const will_dsync_request_t *r,will_dsync_status_t status) {
    return (will_dsync_result_t){.ref=r->ref,.lane=r->lane,.seq=r->seq,.status=status};
}
static void finish(client_t *c,will_dsync_status_t status,uint64_t value,uint64_t marker) {
    c->status=(uint8_t)status;c->result_value=value;c->result_marker=marker;
}
static will_dsync_result_t recorded(const object_t *o,unsigned index) {
    const client_t *c=&o->clients[index];
    return (will_dsync_result_t){.ref=o->ref,.lane=index%WILL_DSYNC_LANES,.seq=c->seq,
        .status=(will_dsync_status_t)c->status,.value=c->result_value,.marker=c->result_marker};
}
static void emit(will_dsync_core_t *s,object_t *o,unsigned idx) {
    if(s->emit){will_dsync_result_t r=recorded(o,idx);s->emit(s->ctx,(uint8_t)(idx/WILL_DSYNC_LANES+1),o->clients[idx].epoch,&r);}
}
static void dequeue(object_t *o,unsigned idx) {
    for(unsigned i=0;i<o->qcount;++i) if(o->queue[i]==idx){
        --o->qcount;memmove(&o->queue[i],&o->queue[i+1],o->qcount-i);return;
    }
}
static void seal(will_dsync_core_t *s,object_t *o) {
    o->sealed=true;
    /* Lock holder is not released by failure. Waiters get definitive fail-closed. */
    for(unsigned i=0;i<CLIENTS;++i) if(o->clients[i].status==WILL_DSYNC_QUEUED){
        finish(&o->clients[i],WILL_DSYNC_OWNERDEAD,0,0);emit(s,o,i);
    }
    o->qcount=0;
}
static void grant(will_dsync_core_t *s,object_t *o,unsigned idx,bool notify) {
    if(o->version==UINT64_MAX){
        seal(s,o);finish(&o->clients[idx],WILL_DSYNC_OWNERDEAD,0,0);
        return;
    }
    o->holder=(uint8_t)idx;finish(&o->clients[idx],WILL_DSYNC_GRANTED,++o->version,o->marker);
    if(notify)emit(s,o,idx);
}
will_dsync_core_t *will_dsync_core_create(uint8_t local,will_dsync_emit_t cb,void *ctx) {
    if(!local || local>WILL_NODE_CAPACITY)return NULL;
    will_dsync_core_t *s=calloc(1,sizeof(*s));
    if(s){s->local=local;s->emit=cb;s->ctx=ctx;}return s;
}
void will_dsync_core_destroy(will_dsync_core_t *s){free(s);}
bool will_dsync_core_define(will_dsync_core_t *s,will_dsync_ref_t ref,bool mutex) {
    if(!s || ref.home!=s->local || !ref.generation || !ref.object)return false;
    object_t *o=lookup(s,ref);
    if(o){if(!o->sealed || o->ref.generation>=ref.generation)return false;}
    else for(unsigned i=0;i<WILL_DSYNC_OBJECTS;++i) if(!s->objects[i].used){o=&s->objects[i];break;}
    if(!o)return false;
    memset(o,0,sizeof(*o));o->used=true;o->ref=ref;o->mutex=mutex;o->holder=NO_CLIENT;return true;
}
void will_dsync_core_seal(will_dsync_core_t *s,will_dsync_ref_t ref) {
    object_t *o=lookup(s,ref);if(o && equal(o->ref,ref))seal(s,o);
}
static bool operation_valid(const object_t *o,const will_dsync_request_t *r) {
    switch(r->op){
    case WILL_DSYNC_SIGNAL: return !o->mutex && !r->value && !r->marker;
    case WILL_DSYNC_WAIT_AFTER: return !o->mutex && !r->marker;
    case WILL_DSYNC_LOCK: case WILL_DSYNC_TRYLOCK: return o->mutex && !r->value && !r->marker;
    case WILL_DSYNC_UNLOCK: return o->mutex && r->value;
    default: return false;
    }
}
will_dsync_result_t will_dsync_core_receive(will_dsync_core_t *s,uint8_t peer,uint64_t epoch,const will_dsync_request_t *r) {
    if(!r)return (will_dsync_result_t){.status=WILL_DSYNC_INVALID};
    if(!s || !peer || peer>WILL_NODE_CAPACITY || !epoch || r->lane>=WILL_DSYNC_LANES || !r->seq ||
       r->op<WILL_DSYNC_SIGNAL || r->op>WILL_DSYNC_CANCEL)return result(r,WILL_DSYNC_INVALID);
    object_t *o=lookup(s,r->ref);
    if(!o || !equal(o->ref,r->ref))return result(r,WILL_DSYNC_STALE);
    if(o->sealed)return result(r,WILL_DSYNC_OWNERDEAD);
    unsigned idx=(peer-1)*WILL_DSYNC_LANES+r->lane;
    client_t *c=&o->clients[idx];
    if(c->epoch && c->epoch!=epoch)return result(r,WILL_DSYNC_OWNERDEAD);
    if(r->seq<c->seq)return result(r,WILL_DSYNC_RETIRED);
    if(r->op==WILL_DSYNC_QUERY || r->op==WILL_DSYNC_CANCEL){
        if(r->value || r->marker)return result(r,WILL_DSYNC_INVALID);
        if(r->seq==c->seq){
            if(r->op==WILL_DSYNC_CANCEL && c->status==WILL_DSYNC_QUEUED){
                dequeue(o,idx);finish(c,WILL_DSYNC_CANCELLED,0,0);
            }
            return recorded(o,idx);
        }
        if(r->op==WILL_DSYNC_QUERY)return result(r,WILL_DSYNC_UNKNOWN);
        if(c->seq==UINT32_MAX || r->seq!=c->seq+1 || c->status==WILL_DSYNC_QUEUED)return result(r,WILL_DSYNC_UNKNOWN);
        /* Cancel can beat a delayed original. Never grant/release when it arrives. */
        *c=(client_t){.epoch=epoch,.seq=r->seq};
        finish(c,WILL_DSYNC_CANCELLED,0,0);return recorded(o,idx);
    }
    if(r->seq==c->seq){
        if(c->op && (c->op!=r->op || c->value!=r->value || c->marker!=r->marker))return result(r,WILL_DSYNC_INVALID);
        return recorded(o,idx); /* c->op==0 means cancellation tombstone */
    }
    if(c->seq==UINT32_MAX || r->seq!=c->seq+1 || c->status==WILL_DSYNC_QUEUED)return result(r,WILL_DSYNC_UNKNOWN);
    if(!operation_valid(o,r))return result(r,WILL_DSYNC_INVALID);
    /* A valid current holder can only release, not queue itself. The fencing
     * token is independent of the overwritten operation record. */
    if(o->holder==idx && r->op!=WILL_DSYNC_UNLOCK)return result(r,WILL_DSYNC_INVALID);
    *c=(client_t){.epoch=epoch,.seq=r->seq,.op=(uint8_t)r->op,.value=r->value,.marker=r->marker};
    switch(r->op) {
    case WILL_DSYNC_SIGNAL:
        if(o->version==UINT64_MAX){seal(s,o);finish(c,WILL_DSYNC_OWNERDEAD,0,0);break;}
        finish(c,WILL_DSYNC_SIGNALLED,++o->version,0);
        for(unsigned i=0;i<CLIENTS;++i) {
            client_t *w=&o->clients[i];
            if(w->status==WILL_DSYNC_QUEUED && w->value<o->version){
                finish(w,WILL_DSYNC_READY,o->version,0);emit(s,o,i);
            }
        }
        break;
    case WILL_DSYNC_WAIT_AFTER:
        if(o->version>r->value)finish(c,WILL_DSYNC_READY,o->version,0);
        else finish(c,WILL_DSYNC_QUEUED,0,0);
        break;
    case WILL_DSYNC_LOCK: case WILL_DSYNC_TRYLOCK:
        if(o->holder==NO_CLIENT)grant(s,o,idx,false);
        else if(r->op==WILL_DSYNC_TRYLOCK)finish(c,WILL_DSYNC_BUSY,0,0);
        else {finish(c,WILL_DSYNC_QUEUED,0,0);o->queue[o->qcount++]=(uint8_t)idx;}
        break;
    case WILL_DSYNC_UNLOCK:
        if(o->holder!=idx || r->value!=o->version || r->marker<o->marker){
            finish(c,WILL_DSYNC_INVALID,0,0);break;
        }
        o->marker=r->marker;o->holder=NO_CLIENT;
        finish(c,WILL_DSYNC_RELEASED,r->value,o->marker);
        if(o->qcount){unsigned next=o->queue[0];dequeue(o,next);grant(s,o,next,true);}
        break;
    default: break;
    }
    return recorded(o,idx);
}
