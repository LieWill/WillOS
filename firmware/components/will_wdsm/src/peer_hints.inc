/* Advisory owner-view exchange. Only direct, authenticated transfer endpoints
 * propose observations to the current leader. Other replicas consume the
 * leader's scoped, monotonic checkpoint, never a grant to expose local RAM.
 * One 16-page bucket + at most one receipt in each direction per repair. */
enum { H_BUCKET=16, H_HDR=16, H_REQ=H_HDR+4*H_BUCKET, H_REPLY=H_HDR+4, H_KEY=PEER_H+4 };
static uint32_t p_hbit(unsigned pg){return UINT32_C(1)<<(pg%32);}
static uint64_t p_hhash(const peer_key_t *k) {
    if(!k->id)return 0;
    uint8_t b[H_KEY];p_body(b,k);will_write_le(b+PEER_H,k->id,4);
    uint64_t h=UINT64_C(14695981039346656037);
    for(unsigned i=0;i<sizeof(b);++i)h=(h^b[i])*UINT64_C(1099511628211);
    return h;
}
static void p_hversion(will_wdsm_memory_t *m) {
    peer_pages_t *p=m->peer;
    if(m->local==memory_leader(m) && p->hint_revision<UINT32_MAX)++p->hint_revision;
}
static void p_hquarantine(will_wdsm_memory_t *m,unsigned pg) {
    m->peer->quarantine[pg/32]|=p_hbit(pg);
    m->peer->view.owner[pg]=P_CONFLICT;
    object_t *o=&m->managed->objects[pg];
    if(o->state==VALID) {o->state=FROZEN;will_page_pool_freeze(&m->managed->pool,pg);}
}
static bool p_hmerge(will_wdsm_memory_t *m,const peer_key_t *k,bool direct) {
    peer_pages_t *p=m->peer; unsigned pg=k->page;
    /* Never publish different content under an exhausted checkpoint. The
     * critical transfer still succeeds; a fresh leader term reopens gossip. */
    if(m->local==memory_leader(m) && p->hint_revision==UINT32_MAX)return false;
    if(!k->id || k->serial==UINT32_MAX || (p->quarantine[pg/32]&p_hbit(pg)))return false;
    const will_member_view_t *v=will_txn_view(m->txn);
    if(!direct && (v->epoch[k->source]!=k->source_epoch || v->epoch[k->target]!=k->target_epoch))
        return false; /* a stale boot can be a clue, but cannot establish a new checkpoint */
    peer_hint_t route=p_hint(m,pg), *r=&route;
    if(!r->node || r->gen!=k->gen || r->bytes!=k->bytes)return false;
    int order=will_peer_serial_order(r->serial,k->serial+1);
    if (order==-2) {
        /* A long partition needs a fresh LOCATE from an actual live token. */
        if (!m->managed->objects[pg].ram.data) p->view.owner[pg]=P_UNKNOWN;
        return false;
    }
    if (!order && r->node<=WILL_WCP_MAX_NODES && r->node!=k->target) {
        p_hquarantine(m,pg); return false;
    }
    peer_key_t *old=p->observations+pg; uint32_t bit=p_hbit(pg);
    if(old->id && old->gen==k->gen && old->serial>=k->serial) {
        if(old->serial==k->serial && !p_same(old,k)) {p_hquarantine(m,pg);return false;}
        if(direct && p_same(old,k))p->direct[pg/32]|=bit;
        return true;
    }
    object_t *o=&m->managed->objects[pg];
    if(o->state==VALID && o->generation==k->gen && o->ownership==k->serial+1 &&
        k->target!=m->local) {p_hquarantine(m,pg);return false;}
    p->hint_digest^=p_hhash(old)^p_hhash(k);*old=*k;
    if(direct) {p->direct[pg/32]|=bit;p->outgoing[pg/32]|=bit;}
    else {p->direct[pg/32]&=~bit;p->outgoing[pg/32]&=~bit;++p->stats.hints_learned;}
    p_hversion(m);
    /* A retained source must stay fenced until its exact ACK. Never even
     * redirect an unresolved ACQUIRE based on a directory observation. */
    bool wait=false;
    for(unsigned i=0;i<PEER_SLOTS;++i)
        if(p->waits[i].key.id && p->waits[i].key.page==pg && p->waits[i].sent)wait=true;
    if(!wait && !o->ram.data && k->target!=m->local && r->serial<k->serial+1) {
        p_record(p,pg,k->gen,k->target,k->serial+1);
    }
    return true;
}
static void p_hprune(will_wdsm_memory_t *m,uint64_t revision) {
    peer_pages_t *p=m->peer;if(revision==p->hint_anchor_rev)return;
    bool complete=true;
    for(unsigned i=0;i<WILL_TXN_RESOURCES;++i) {
        peer_key_t *o=p->observations+i;
        if(!o->id)continue;
        will_resource_t a;
        if(!will_txn_get(m->txn,i,&a)){complete=false;continue;}
        if(a.generation==o->gen)continue;
        if(m->local==memory_leader(m) && p->hint_revision==UINT32_MAX){complete=false;break;}
        p->hint_digest^=p_hhash(o);*o=(peer_key_t){0};
        p->direct[i/32]&=~p_hbit(i);p->outgoing[i/32]&=~p_hbit(i);
        p_hversion(m);
    }
    if(complete)p->hint_anchor_rev=revision;
}
static void p_hkey(uint8_t *dst,const peer_key_t *k) {p_body(dst,k);will_write_le(dst+PEER_H,k->id,4);}
static bool p_hdecode(const uint8_t *src,peer_key_t *k) {
    will_wcp_message_t inner={.data=src,.length=PEER_H,.transaction=will_read_le(src+PEER_H,4)};
    return p_key(&inner,k);
}
static void p_hhead(will_wdsm_memory_t *m,uint8_t *b,unsigned bucket,unsigned flags) {
    memset(b,0,H_HDR);b[0]=1;b[1]=bucket;b[2]=flags;
    const will_member_view_t *v=will_txn_view(m->txn);
    will_write_le(b+4,v->leader.term,4);will_write_le(b+8,v->epoch[v->leader.leader_id],8);
}
static bool p_hsend(will_wdsm_memory_t *m,uint8_t dst,will_wcp_type_t type,uint32_t id,
                    const uint8_t *b,size_t len) {
    const will_wcp_options_t opt={WILL_WCP_P1,true,id};
    return will_wcp_send(m->net,dst,type,b,len,&opt,NULL,NULL,NULL)==WILL_WCP_OK;
}
static bool p_hrx(will_wdsm_memory_t *m,const will_wcp_message_t *msg) {
    peer_pages_t *p=m->peer;const uint8_t *b=msg->data;
    const will_member_view_t *v=will_txn_view(m->txn);uint8_t leader=v->leader.leader_id;
    if(!p_online(m)||!msg->transaction || msg->length<H_HDR || b[0]!=1 || b[1]>=16 || b[3] ||
        will_read_le(b+4,4)!=v->leader.term || will_read_le(b+8,8)!=v->epoch[leader] ||
        !p_session(m,msg->peer,v->epoch[msg->peer]))return false;
    unsigned bank=b[1];
    if(msg->type==WILL_WCP_HINT_SYNC) {
        if(m->local!=leader || (b[2]&~1u) || msg->length!=H_REQ+((b[2]&1)?H_KEY:0))return false;
        unsigned flags=0;uint8_t out[H_REPLY+H_KEY];peer_key_t offered={0};
        if(b[2]&1) {
            if(!p_hdecode(b+H_REQ,&offered) || (msg->peer!=offered.source && msg->peer!=offered.target))
                return false; /* an arbitrary third peer cannot mint evidence */
            if(p_hmerge(m,&offered,false))flags|=2;
        }
        const peer_key_t *send=NULL;
        for(unsigned j=0;j<H_BUCKET;++j) {
            unsigned pg=bank*H_BUCKET+j;const peer_key_t *o=p->observations+pg;
            if(o->id && !(p->quarantine[pg/32]&p_hbit(pg)) &&
                (uint32_t)p_hhash(o)!=(uint32_t)will_read_le(b+H_HDR+j*4,4)) {send=o;flags|=1;break;}
        }
        p_hhead(m,out,bank,flags);will_write_le(out+H_HDR,offered.id,4);
        if(send)p_hkey(out+H_REPLY,send);
        return p_hsend(m,msg->peer,WILL_WCP_HINT_REPLY,msg->transaction,out,H_REPLY+(send?H_KEY:0));
    }
    if(msg->peer!=leader || m->local==leader || b[2]&~3u || msg->length!=H_REPLY+((b[2]&1)?H_KEY:0))return false;
    if(p->hint_ticket!=msg->transaction)return true; /* obsolete/reordered response */
    if((b[2]&2) && p->hint_offer.id && will_read_le(b+H_HDR,4)==p->hint_offer.id &&
        p_same(&p->hint_offer,p->observations+p->hint_offer.page))
        p->outgoing[p->hint_offer.page/32]&=~p_hbit(p->hint_offer.page);
    if(b[2]&1) {
        peer_key_t k;
        if(!p_hdecode(b+H_REPLY,&k) || k.page/H_BUCKET!=bank)return false;
        p_hmerge(m,&k,false); /* stale replies are a no-op */
    }
    p->hint_ticket=0;return true;
}
static void p_hpoll(will_wdsm_memory_t *m,uint64_t now) {
    peer_pages_t *p=m->peer;
    if(!p->hints_needed || now<p->hint_deadline)return;
    /* At most two exchanges/s per follower; back off to 1/5s after full
     * scans with no convergence (e.g. both original reporters powered off). */
    p->hint_deadline=p_after(now,p->hint_flood_round>=32?5000:500);
    if(!p_online(m) || m->local==p->leader || p->hint_digest==p->hint_leader_digest) {
        p->hints_needed=false;return;
    }
    if(!p_id(p))return;
    unsigned bank=p->hint_bucket++%16;
    peer_key_t *offer=NULL;
    for(unsigned i=0;i<WILL_TXN_RESOURCES;++i) {
        unsigned pg=p->hint_offer_cursor++;
        if(p->outgoing[pg/32]&p_hbit(pg)) {offer=p->observations+pg;break;}
    }
    uint8_t b[H_REQ+H_KEY];p_hhead(m,b,bank,offer?1:0);
    for(unsigned j=0;j<H_BUCKET;++j)
        will_write_le(b+H_HDR+j*4,(uint32_t)p_hhash(p->observations+bank*H_BUCKET+j),4);
    if(offer)p_hkey(b+H_REQ,offer);
    if(p_hsend(m,p->leader,WILL_WCP_HINT_SYNC,p->nonce,b,H_REQ+(offer?H_KEY:0))) {
        p->hint_ticket=p->nonce;p->hint_offer=offer?*offer:(peer_key_t){0};
        ++p->stats.hint_exchanges;if(p->hint_flood_round<UINT32_MAX)++p->hint_flood_round;
    }
}
