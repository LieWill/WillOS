/* Included by ownership.c: the only access to object_t and the page pool is on
 * the network owner task. WCP authenticates both unicast and broadcast.
 * The allocation directory names an immutable home, never a grant to recreate
 * bytes. Only a committed allocation or a matching received token publishes. */
#include "willos/wdsm/fault_fifo.h"
#ifdef WILL_FLOW_TRACE
#include "willos/flow_trace.h"
#endif
_Static_assert((unsigned)PEER_H==(unsigned)WILL_WCP_P2P_KEY_BYTES &&
               (unsigned)WILL_POOL_PAGE_BYTES==(unsigned)WILL_WCP_P2P_PAGE_BYTES,
               "P2P custody wire geometry");
static uint64_t p_after(uint64_t now, uint64_t delta) {
    return UINT64_MAX - now < delta ? UINT64_MAX : now + delta;
}
static bool p_session(const will_wdsm_memory_t *m, unsigned id, uint64_t epoch) {
    const will_member_view_t *v = will_txn_view(m->txn);
    if (!epoch || id == 0 || id > WILL_WCP_MAX_NODES ||
        !(v->roster & will_member_bit(id)) || v->epoch[id] != epoch) return false;
    if (id == m->local) return epoch == will_wcp_epoch(m->net);
    will_wcp_node_status_t n;
    return will_wcp_node_status(m->net, id, &n) && n.online && n.epoch == epoch;
}
static bool p_online(const will_wdsm_memory_t *m) {
    const peer_pages_t *p = m->peer;
    const will_member_view_t *v = will_txn_view(m->txn);
    if (!p || !v->version || will_txn_storage_failed(m->txn) ||
        !(v->synchronized & will_member_bit(m->local))) return false;
    if (v->leader.leader_id == m->local) return true;
    return p->term == v->leader.term && p->leader == v->leader.leader_id &&
           p_session(m, p->leader, p->leader_epoch) && memory_now(m) < p->until;
}
static void p_body(uint8_t b[PEER_H], const peer_key_t *k) {
    memset(b, 0, PEER_H);
    b[0]=k->page; b[1]=k->source; b[2]=k->target;
    will_write_le(b+4,k->gen,4); will_write_le(b+8,k->serial,4);
    will_write_le(b+12,k->bytes,2);
    will_write_le(b+16,k->source_epoch,8); will_write_le(b+24,k->target_epoch,8);
}
static bool p_key(const will_wcp_message_t *msg,peer_key_t *k) {
    const uint8_t *b=msg->data;
    if (msg->length<PEER_H || !msg->transaction || b[3] || b[14] || b[15]) return false;
    *k=(peer_key_t){.page=b[0],.source=b[1],.target=b[2],.gen=will_read_le(b+4,4),
        .serial=will_read_le(b+8,4),.bytes=will_read_le(b+12,2),
        .source_epoch=will_read_le(b+16,8),.target_epoch=will_read_le(b+24,8),
        .id=msg->transaction};
    return will_txn_page_valid(k->page) && k->gen && k->serial && k->source!=k->target &&
        k->source && k->source<=WILL_WCP_MAX_NODES && k->target && k->target<=WILL_WCP_MAX_NODES &&
        k->bytes==WILL_POOL_PAGE_BYTES && k->source_epoch && k->target_epoch;
}
static bool p_same(const peer_key_t *a,const peer_key_t *b) {
    return a->page==b->page && a->source==b->source && a->target==b->target &&
        a->gen==b->gen && a->serial==b->serial && a->bytes==b->bytes && a->id==b->id &&
        a->source_epoch==b->source_epoch && a->target_epoch==b->target_epoch;
}
static uint32_t p_id(peer_pages_t *p) { return p->nonce==UINT32_MAX ? 0 : ++p->nonce; }
static void p_overlay(void *ctx,will_page_id_t page,will_page_entry_t *e) {
    will_wdsm_memory_t *m=ctx;
    peer_pages_t *p=m->peer;
    if (e->generation>p->generation[page])
        p_record(p,page,e->generation,e->owner,e->ownership);
    peer_hint_t r=p_route(p,page);
    if (e->state!=WILL_PAGE_OWNED || !e->bytes || r.gen!=e->generation || r.bytes!=e->bytes) return;
    if (r.node>WILL_WCP_MAX_NODES) {
        e->state=WILL_PAGE_MIGRATING;
        return;
    }
    e->owner=r.node; e->ownership=r.serial;
    if (m->managed->objects[page].state==FROZEN) e->state=WILL_PAGE_MIGRATING;
}
static peer_hint_t p_hint(will_wdsm_memory_t *m,unsigned page) {
    will_page_entry_t e;
    if (will_gaddr_anchor(m->directory,page,&e)==WILL_OK) p_overlay(m,page,&e);
    peer_hint_t r=p_route(m->peer,page);
    const peer_key_t *o=m->peer->observations+page;
    if(o->id && r.gen==o->gen && r.bytes==o->bytes && o->target!=m->local &&
       o->serial<UINT32_MAX && will_peer_serial_order(r.serial,o->serial+1)==1 &&
       r.node!=P_CONFLICT && !m->managed->objects[page].ram.data) {
        bool sent=false;
        for(unsigned i=0;i<PEER_SLOTS;++i)
            if(m->peer->waits[i].sent && m->peer->waits[i].key.page==page) sent=true;
        if(!sent) p_record(m->peer,page,r.gen,o->target,o->serial+1);
    }
    return p_route(m->peer,page);
}
static bool p_live_object(will_wdsm_memory_t *m,unsigned page,uint32_t gen) {
    object_t *o=&m->managed->objects[page];
    return o->ram.data && o->generation==gen &&
           (o->state==VALID || o->state==FROZEN);
}
static will_wcp_status_t p_send(will_wdsm_memory_t *m,uint8_t dst,will_wcp_type_t type,
        uint32_t id,const uint8_t *b,size_t n,const void *payload,size_t bytes) {
    const will_wcp_options_t opt={type==WILL_WCP_P2P_TRANSFER?WILL_WCP_P1:WILL_WCP_P0,true,id};
    return will_wcp_send_prefixed(m->net,dst,type,b,n,payload,bytes,&opt,NULL,NULL,NULL);
}
#include "peer_hints.inc"
static uint8_t p_worker(unsigned leader,unsigned node) {
    return node==leader ? 0 : (uint8_t)(1u<<(node-1-(node>leader)));
}
static uint64_t p_idle(const will_wdsm_memory_t *m,uint64_t now) {
    return p_after(now,PEER_IDLE_MS+((will_wcp_epoch(m->net)^now^(m->local*7919u))%(PEER_JITTER_MS+1)));
}
static void p_keep_done(will_wcp_status_t status,void *ctx) {
    will_wdsm_memory_t *m=ctx;
    m->peer->keep_ticket=0;
    if(status!=WILL_WCP_OK) m->peer->keep_due=p_after(memory_now(m),PEER_RETRY_MS);
}
static bool p_lease_rx(will_wdsm_memory_t *m,const will_wcp_message_t *msg) {
    if ((msg->length!=16 && msg->length!=60) || !msg->transaction ||
        will_txn_storage_failed(m->txn)) return false;
    const uint8_t *b=msg->data;
    const will_member_view_t *v=will_txn_view(m->txn);
    uint8_t leader=v->leader.leader_id;
    uint64_t epoch=will_read_le(b+8,8),now=memory_now(m);
    if (!v->version || b[1]!=4 || b[2]!=leader ||
        will_read_le(b+4,4)!=v->leader.term || !p_session(m,leader,epoch) ||
        !p_session(m,msg->peer,v->epoch[msg->peer])) return false;
    peer_pages_t *p=m->peer;
    if (p->leader!=leader || p->term!=v->leader.term || p->leader_epoch!=epoch) return false;
    if (msg->length==16) {
        if (b[3]) return false;
        if (!b[0]) return m->local==leader;
        if (b[0]!=2 || msg->peer!=leader) return false;
        p->keep_due=now;
        ownership_wake(m);
        return true;
    }
    if (b[0]!=1 || msg->peer!=leader || m->local==leader) return false;
    uint32_t seq=will_read_le(b+16,4), view=will_read_le(b+20,4);
    if (!seq || seq!=msg->transaction || seq<=p->observed_sequence || !view || view<v->version) return false;
    p->observed_sequence=seq; p->stats.heartbeat_sequence=seq;
    p->stats.alive=b[3];
    if (!(b[3]&p_worker(leader,m->local))) {
        if (p->until && now>=p->repair_after && will_txn_request_directory_sync(m->txn))
            p->repair_after=p_after(now,PEER_TTL_MS);
        p->until=0;
        p->keep_due=now;
        ownership_wake(m);
        return true;
    }
    p->stats.leader_diagnostic_ms=will_read_le(b+40,8); /* not used to compare node clocks */
    uint64_t rev=will_read_le(b+24,8),sum=will_read_le(b+32,8),local_rev=UINT64_MAX,local_sum=0;
    p->stats.directory_revision=rev;p->stats.directory_digest=sum;
    p->stats.directory_matches=will_txn_directory_digest(m->txn,&local_rev,&local_sum) &&
                               view==v->version && rev==local_rev && sum==local_sum;
    if (local_rev!=UINT64_MAX) p_hprune(m,local_rev);
    uint32_t hr=will_read_le(b+48,4); uint64_t hd=will_read_le(b+52,8);
    if(hr<p->stats.hint_checkpoint) return false; /* checkpoint scoped to this leader boot+term */
    p->stats.hint_checkpoint=hr;p->hint_leader_digest=hd;
    bool want=hd!=p->hint_digest && p->stats.directory_matches;
    bool consecutive=want && p->hint_mismatch; p->hint_mismatch=want;
    if (consecutive && !p->hints_needed) {p->hint_deadline=p_after(now,100+((epoch^now^(m->local*7919u))%201));p->hint_flood_round=0;}
    p->hints_needed=consecutive;
    if (!want && p->stats.directory_matches && hd==p->hint_digest) {
        memset(p->outgoing,0,sizeof(p->outgoing));p->hint_ticket=0;
    }
    if (!p->stats.directory_matches) {
        ++p->stats.directory_mismatches;
        /* Debounce in-flight normal COMMIT fanout. A stale leader snapshot
         * never overwrites a higher generation: txn_restore also enforces it. */
        if (rev>=local_rev && p->mismatch_seen && p->mismatch_rev==rev &&
            p->mismatch_digest==sum && now>=p->repair_after && will_txn_request_directory_sync(m->txn)) {
            ++p->stats.directory_repairs; p->repair_after=p_after(now,2*PEER_TTL_MS);
        }
        p->mismatch_seen=true;p->mismatch_rev=rev;p->mismatch_digest=sum;
    } else p->mismatch_seen=false;
    p->until=p_after(now,PEER_TTL_MS); ++p->stats.grants;
    ownership_wake(m);
    return true;
}
static void p_lease_poll(will_wdsm_memory_t *m,uint64_t now) {
    peer_pages_t *p=m->peer;
    const will_member_view_t *v=will_txn_view(m->txn);
    uint8_t id=v->leader.leader_id;
    if (p->leader!=id || p->term!=v->leader.term || p->leader_epoch!=v->epoch[id]) {
        p->until=p->keep_due=0; p->probe_due=0; p->probed=0;p->lease_sequence=p->observed_sequence=0;
        p->stats.heartbeat_sequence=0;p->stats.hint_checkpoint=p->hint_ticket=0;
        p->hints_needed=false;p->hint_revision=m->local==id?1:0;p->hint_leader_digest=0;
        memcpy(p->outgoing,p->direct,sizeof(p->outgoing));
        p->stats.directory_matches=p->mismatch_seen=false;p->repair_after=0;
        p->leader=id; p->term=v->leader.term; p->leader_epoch=v->epoch[id];
    }
    if (!id || !v->version || !p_session(m,id,p->leader_epoch)) {
        p->keep_due=p->probe_due=0;
        return;
    }
    uint8_t b[60]={0,4,id};
    will_write_le(b+4,p->term,4); will_write_le(b+8,p->leader_epoch,8);
    if (id!=m->local) {
        if (!p->keep_due) p->keep_due=p_idle(m,now);
        if (now<p->keep_due || p->keep_ticket || !p_id(p)) return;
        const will_wcp_options_t opt={WILL_WCP_P0,true,p->nonce};
        p->keep_due=p_after(now,PEER_RETRY_MS);
        if (will_wcp_send(m->net,id,WILL_WCP_PAGE_LEASE,b,16,&opt,p_keep_done,m,
                          &p->keep_ticket)==WILL_WCP_OK) {
            ++p->stats.keepalives;
            p->keep_due=p_idle(m,now);
        }
        return;
    }
    if (now<p->probe_due) return;
    p->probe_due=p_after(now,PEER_PROBE_MS);
    uint64_t rev,sum;
    if (p->lease_sequence==UINT32_MAX || !will_txn_directory_digest(m->txn,&rev,&sum)) return;
    p_hprune(m,rev);
    uint8_t alive=0;
    for (unsigned n=1;n<=WILL_WCP_MAX_NODES;++n) {
        will_node_mask_t bit=will_member_bit(n);
        if (n==id || !(v->roster&bit)) continue;
        uint64_t last=0;
        bool seen=will_wcp_last_rx(m->net,n,&last);
        uint64_t age=now>=last ? now-last : 0;
        if (seen && age<PEER_SUSPECT_MS) p->probed&=~bit;
        else if (now>=p->next_probe[n] && p_id(p)) {
            b[0]=2;
            if (p_send(m,n,WILL_WCP_PAGE_LEASE,p->nonce,b,16,NULL,0)==WILL_WCP_OK) {
                p->probed|=bit; ++p->stats.probes;
                p->next_probe[n]=p_after(now,PEER_SUSPECT_MS);
            }
        }
        if (seen && (age<PEER_OFFLINE_MS || !(p->probed&bit)) &&
            (v->synchronized&bit)) alive|=p_worker(id,n);
    }
    p->stats.offline_events+=__builtin_popcount(p->stats.alive & ~alive);
    p->stats.alive=alive;
    b[0]=1; b[3]=alive;
    will_write_le(b+16,++p->lease_sequence,4);will_write_le(b+20,v->version,4);
    will_write_le(b+24,rev,8);will_write_le(b+32,sum,8);will_write_le(b+40,now,8);
    will_write_le(b+48,p->hint_revision,4);will_write_le(b+52,p->hint_digest,8);
    if (will_wcp_broadcast(m->net,WILL_WCP_PAGE_LEASE,p->lease_sequence,b,sizeof(b))==WILL_WCP_OK)
        ++p->stats.beacons;
    else p->probe_due=p_after(now,PEER_RETRY_MS);
}
/* WCP completion OK means the remote WDSM handler accepted the transfer.
 * This is NOT a TAKEN receipt: the old extent stays frozen until the exact
 * custody receipt arrives. Record delivery so duplicate ACQUIRE messages
 * cannot cause another full snapshot while that receipt is uncertain. */
static void p_data_done(will_wcp_status_t status,void *ctx) {
    peer_send_t *s=ctx;
    if (status==WILL_WCP_OK) s->delivered=true;
}
static void p_data_submitted(will_wdsm_memory_t *m,peer_send_t *s) {
    ++m->peer->stats.data_tx;
    if (s->attempts<4) ++s->attempts;
    s->query_issued=s->reacquire_seen=false;
}
static bool p_data(will_wdsm_memory_t *m,peer_send_t *s,uint64_t now) {
    const peer_key_t *k=&s->key;
    if (will_wcp_ticket_pending(m->net,s->ticket)) {
        s->retry=p_after(now,PEER_RETRY_MS); return false;
    }
    s->ticket=0;
    s->retry=p_after(now,(uint64_t)PEER_RETRY_MS<<s->attempts);
    if (!p_online(m) || !p_session(m,k->target,k->target_epoch)) return false;
    /* A terminal WCP result (including timeout) is not authority to thaw
     * or immediately retransmit. Query first. Only an uncertain transfer
     * followed by an exact renewed ACQUIRE permits another full submission.
     * A late ACQUIRE alone is not proof of nonpublication, so allow at most
     * one resubmission per query cycle; the existing target dedup still
     * validates custody independently. A delivered page needs only receipts. */
    if (s->attempts && (s->delivered || !s->query_issued || !s->reacquire_seen)) {
        uint8_t query[PEER_H]; p_body(query,k);
        will_wcp_options_t opt={WILL_WCP_P0,true,k->id};
        if (will_wcp_send(m->net,k->target,WILL_WCP_P2P_TAKEN_QUERY,query,sizeof(query),&opt,NULL,NULL,&s->ticket)==WILL_WCP_OK) {
            ++m->peer->stats.queries;
            s->query_issued=true;
            if (s->attempts<4) ++s->attempts;
        } else s->retry=p_after(now,10);
        return false;
    }
    object_t *o=&m->managed->objects[k->page];
    if (o->state!=FROZEN || !matches(o,k->gen,k->serial,k->bytes)) return false;
    if(will_page_pool_single_page(&m->managed->pool,k->page)){
        will_wcp_reservation_t h={0}; uint8_t *buf=NULL;
        will_wcp_options_t opt={WILL_WCP_P1,true,k->id};
        if(k->bytes!=WILL_POOL_PAGE_BYTES||(!range_guarded(m)&&k->page!=0))return false;
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
        static bool reserve_skip,submit_skip;
        if(will_pair_guard_get_mode()==5&&!reserve_skip) {
            reserve_skip=true;unsigned g,r,c;bool rw;
            will_pair_guard_sample(&g,&r,&c,&rw);
            if(rw)abort();
            ESP_LOGI("wdsm","PAIR INJECT reserved_busy deny=1 frozen=1");
            s->retry=p_after(now,10);return false;
        }
#endif
        will_wcp_status_t rc=will_wcp_tx_reserve(m->net,k->target,WILL_WCP_P2P_TRANSFER,
                            PEER_H+4+k->bytes,&opt,0,&h,&buf);
        if(rc!=WILL_WCP_OK){s->retry=p_after(now,10);return false;}
        if(!will_page_pool_snapshot_into(&m->managed->pool,k->page,buf+PEER_H+4)){
            will_wcp_tx_release(h);return false; /* still frozen */
        }
        uint32_t c=checksum(buf+PEER_H+4,k->bytes);
        if(s->crc_ready&&s->crc!=c){will_wcp_tx_release(h);return false;} /* never send changed contents */
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
        if(will_pair_guard_get_mode()==5&&s->crc_ready){
            unsigned g,r,cycles;bool rw;will_pair_guard_sample(&g,&r,&cycles,&rw);if(rw)abort();
            ESP_LOGI("wdsm","PAIR INJECT retry_crc=%08lx equal=1 deny=1 frozen=1",(unsigned long)c);
        }
#endif
        s->crc=c;s->crc_ready=true;p_body(buf,k);will_write_le(buf+PEER_H,c,4);
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
        if(will_pair_guard_get_mode()==5&&!submit_skip){
            submit_skip=true;unsigned g,r,cycles;bool rw;
            will_pair_guard_sample(&g,&r,&cycles,&rw);if(rw)abort();
            ESP_LOGI("wdsm","PAIR INJECT submit_rejected deny=1 frozen=1 crc=%08lx",(unsigned long)c);
            will_wcp_tx_release(h);s->retry=p_after(now,10);return false;
        }
#endif
        if(will_wcp_tx_submit(h,p_data_done,s,&s->ticket)==WILL_WCP_OK){
            p_data_submitted(m,s);
            return true;
        }else{will_wcp_tx_release(h);s->retry=p_after(now,10);}
        return false;
    }
    uint8_t b[PEER_H+4]; p_body(b,k); will_write_le(b+PEER_H,s->crc,4);
    /* WCP copies into its own reserved TX buffer synchronously. The service
     * alias remains immutable while this transfer is outstanding. */
    const uint8_t *frozen=will_page_pool_frozen_data(&m->managed->pool,k->page);
    if (!frozen || frozen!=o->ram.data) return false;
    will_wcp_options_t opt={WILL_WCP_P1,true,k->id};
    if (will_wcp_send_prefixed(m->net,k->target,WILL_WCP_P2P_TRANSFER,b,sizeof(b),frozen,k->bytes,
                              &opt,p_data_done,s,&s->ticket)==WILL_WCP_OK) {
        p_data_submitted(m,s);
        return true;
    } else s->retry=p_after(now,10);
    return false;
}
/* Only a real cleared receipt can advance a previously capacity-blocked
 * acquisition. No authority or data changes here: the normal wait poll
 * rechecks the lease, route, epoch, generation and capacity. */
static void p_receipt_returned(will_wdsm_memory_t *m) {
    if (!m || !m->peer || m->managed->stopping || !m->peer->receipt_wake) return;
    const uint64_t now=memory_now(m);
    peer_wait_t *oldest=NULL;
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        peer_wait_t *w=m->peer->waits+i;
        if (w->key.id && w->done && w->receipt_blocked && !w->sent &&
            !w->stage && w->deadline>now && w->retry>now &&
            (!oldest || w->key.id<oldest->key.id)) oldest=w;
    }
    if (oldest) {
        oldest->receipt_blocked=false;
        oldest->retry=now;
        ++m->peer->stats.receipt_wakes;
        ownership_wake(m);
    }
}
static void p_ack_done(will_wcp_status_t st,void *ctx) {
    peer_ack_t *a=ctx;
    const bool live=a->key.id && a->ticket;
    const bool drain=a->drain_ticket;
    a->ticket=0;
    a->drain_ticket=false;
    if (st!=WILL_WCP_OK || !live) {
        /* An opportunistic confirmation is not a mandatory retry loop.
         * Keep the exact historical receipt for demand/QUERY recovery. */
        if (live && drain) a->retry=UINT64_MAX;
        return;
    }
    will_wdsm_memory_t *m=a->memory;
    if (drain && m && m->peer) ++m->peer->stats.receipt_drain_hits;
    *a=(peer_ack_t){0};
    p_receipt_returned(m);
}
/* A directly authenticated subsequent publication by the prior source
 * proves that its previous frozen extent was relinquished: TRANSFER
 * publication rejects any extant RAM for that page. Unlike an advisory
 * directory hint, this is a statement by that very endpoint/boot.
 * Reclaim ONLY the historical receipt, not a page/token/send slot. */
static void p_reacquire_proof(will_wdsm_memory_t *m,const peer_key_t *k) {
    peer_pages_t *p=m->peer;
    if (!p->receipt_proof || !p_online(m) ||
        (p->quarantine[k->page/32] & (UINT32_C(1)<<(k->page%32)))) return;
    const uint64_t epoch=will_wcp_epoch(m->net);
    for (unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_ack_t *a=p->acks+i;
        const peer_key_t *old=&a->key;
        if (!old->id || !a->announced || a->ticket ||
            old->source!=k->target || old->source_epoch!=k->target_epoch ||
            old->target!=m->local || old->target_epoch!=epoch ||
            old->page!=k->page || old->gen!=k->gen || old->bytes!=k->bytes ||
            will_peer_serial_order(old->serial,k->serial)!=1) continue;
        *a=(peer_ack_t){0};
        ++p->stats.receipt_reacquire_proofs;
        p_receipt_returned(m);
    }
}
static void p_ack(will_wdsm_memory_t *m,peer_ack_t *a,uint64_t now) {
    if (a->ticket) return;
    a->retry=p_after(now,PEER_RETRY_MS);
#ifdef CONFIG_WILL_TEST_DUAL_GUARD
    static bool ack_skip;
    if(will_pair_guard_get_mode()==5&&!ack_skip){
        ack_skip=true;ESP_LOGI("wdsm","PAIR INJECT ack_delay_ms=%u",PEER_RETRY_MS);
        return; /* one scheduling delay; receipt retained, source still frozen */
    }
#endif
    const peer_key_t *k=&a->key;
    if (!p_session(m,k->source,k->source_epoch)) return;
    uint8_t b[PEER_H]; p_body(b,k);
    if (!a->announced) {
        if (will_wcp_broadcast(m->net,WILL_WCP_P2P_TAKEN,k->id,b,sizeof(b))==WILL_WCP_OK) {
            a->announced=true;
            a->retry=UINT64_MAX;
            ++m->peer->stats.announcements;
            m->peer->keep_due=p_idle(m,now);
        }
        return;
    }
    const will_wcp_options_t opt={WILL_WCP_P0,true,k->id};
    a->memory=m;
    will_wcp_send(m->net,k->source,WILL_WCP_P2P_TAKEN,b,sizeof(b),&opt,p_ack_done,a,&a->ticket);
}
static void p_notify(peer_wait_t *w,will_status_t rc) {
    will_gaddr_done_t cb=w->done; void *ctx=w->ctx; uint8_t page=w->key.page;
    w->done=NULL; w->ctx=NULL;
    if (cb) cb(rc,page,ctx);
}
static void p_drop(will_wdsm_memory_t *m,peer_wait_t *w,will_status_t rc) {
    peer_wait_t old=*w; *w=(peer_wait_t){0};
    will_wcp_cancel(m->net,old.ticket);
    if (old.stage) will_page_pool_release(&m->managed->pool,old.key.page,old.stage);
    p_notify(&old,rc);
}
static peer_evidence_t *p_evidence(peer_pages_t *p,const peer_key_t *k,bool create) {
    for(unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_evidence_t *e=p->evidence+i;
        if(e->id==k->id && e->gen==k->gen && e->page==k->page && e->asked_at==k->serial) return e;
    }
    if (!create) return NULL;
    for(unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_evidence_t *e=p->evidence+(p->ev_cursor++%PEER_RECEIPTS);
        bool live=false;
        for(unsigned j=0;e->id && j<PEER_SLOTS;++j) {
            const peer_key_t *q=&p->waits[j].key;
            if(q->id==e->id && q->serial==e->asked_at) live=true;
        }
        if(!live) {
            *e=(peer_evidence_t){.id=k->id,.gen=k->gen,.page=k->page,.asked_at=k->serial};
            return e;
        }
    }
    return NULL;
}

static bool p_receive(will_wcp_t *net,const will_wcp_message_t *msg,void *ctx) {
    will_wdsm_memory_t *m=ctx; peer_pages_t *p=m->peer;
    if (!p || m->managed->stopping || !will_wcp_secure(net)) return false;
    if (msg->type==WILL_WCP_HINT_SYNC || msg->type==WILL_WCP_HINT_REPLY) return p_hrx(m,msg);
    if (msg->type==WILL_WCP_PAGE_LEASE) return p_lease_rx(m,msg);
    peer_key_t k;
    if (!p_key(msg,&k) || !p_session(m,k.source,k.source_epoch) ||
        !p_session(m,k.target,k.target_epoch)) return false;
    if(fixture_page(m,k.page)&&k.bytes!=WILL_POOL_PAGE_BYTES)return false;
    if (msg->type==WILL_WCP_P2P_TAKEN && m->local!=k.source) {
        if (msg->peer!=k.target || msg->length!=PEER_H || m->local==k.target) return false;
        bool merged=p_hmerge(m,&k,false);
        /* msg->peer is the actual new owner, authenticated in its live
         * boot session above. Never use relayed HINT/LOCATE evidence here. */
        if (merged) p_reacquire_proof(m,&k);
        return merged;
    }
    bool to_source=msg->type==WILL_WCP_P2P_ACQUIRE || msg->type==WILL_WCP_P2P_TAKEN ||
                   msg->type==WILL_WCP_P2P_LOCATE;
    if (m->local!=(to_source?k.source:k.target) || msg->peer!=(to_source?k.target:k.source))
        return false;
    const uint64_t now=memory_now(m);
    peer_hint_t route=p_hint(m,k.page), *r=&route; object_t *o=&m->managed->objects[k.page];
    if (p->quarantine[k.page/32] & (UINT32_C(1)<<(k.page%32))) return false;
    if (msg->type==WILL_WCP_P2P_TAKEN_QUERY) {
        if (msg->length!=PEER_H) return false;
        for (unsigned i=0;i<PEER_RECEIPTS;++i) {
            peer_ack_t *a=p->acks+i;
            if (p_same(&a->key,&k)) { p_ack(m,a,now); return true; }
        }
        for (unsigned i=0;i<PEER_SLOTS;++i)
            if (p_same(&p->waits[i].key,&k)) p->waits[i].retry=now;
        return true;
    }
    if (msg->type==WILL_WCP_P2P_LOCATE) {
        /* A location query is not ACQUIRE. It never freezes, copies or
         * creates a page. Only the current live holder can prove a *newer*
         * routing revision; another peer's stale forwarding clue is not proof. */
        if (msg->length!=PEER_H || !p_online(m) || r->node!=m->local ||
            r->gen!=k.gen || r->bytes!=k.bytes || r->serial<=k.serial ||
            o->state!=VALID || !matches(o,k.gen,r->serial,k.bytes)) return true;
        uint8_t b[PEER_H+4]; p_body(b,&k); will_write_le(b+PEER_H,r->serial,4);
        return p_send(m,k.target,WILL_WCP_P2P_LOCATION,k.id,b,sizeof(b),NULL,0)==WILL_WCP_OK;
    }
    if (msg->type==WILL_WCP_P2P_LOCATION) {
        if (msg->length!=PEER_H+4 || !p_online(m) || r->gen!=k.gen || r->bytes!=k.bytes)
            return false;
        uint32_t serial=will_read_le(msg->data+PEER_H,4);
        peer_evidence_t *ev=p_evidence(p,&k,false);
        if (!ev || serial<=k.serial ||
            !(ev->asked & will_member_bit(k.source))) return true;
        if (ev->proved==serial && ev->holder!=k.source) {
            /* Impossible with honest crash-stop participants. Do not choose a
             * winner if this invariant is ever violated. Never auto-unfreeze. */
            p->quarantine[k.page/32]|=UINT32_C(1)<<(k.page%32);
            p_hquarantine(m,k.page);
            ownership_wake(m); return false;
        }
        if (serial>ev->proved) {
            ev->proved=serial; ev->holder=k.source;
        }
        for (unsigned i=0;i<PEER_SLOTS;++i) {
            peer_wait_t *w=p->waits+i;
            if (w->key.id!=k.id || w->key.page!=k.page || w->key.gen!=k.gen ||
                w->key.target_epoch!=k.target_epoch || k.serial!=w->key.serial ||
                serial<=k.serial || serial<r->serial || o->ram.data) continue;
            if (++w->redirects>2*WILL_WCP_MAX_NODES) { p_drop(m,w,WILL_ERR_BUSY); return true; }
            p_record(p,k.page,k.gen,k.source,serial); will_wcp_cancel(m->net,w->ticket); w->ticket=0;
            w->sent=false; w->key.source=k.source;
            w->key.serial=serial; w->key.source_epoch=0;
            w->seek_due=p_after(now,3*PEER_RETRY_MS); w->retry=now; ++p->stats.redirects;
            ownership_wake(m); return true;
        }
        return true;
    }
    if (msg->type==WILL_WCP_P2P_TAKEN) {
        /* A queued pre-partition receipt cannot establish boot freshness.
         * Reject while disconnected; query again after a new leader lease. */
        if (msg->length!=PEER_H || !p_online(m)) return false;
        for (unsigned i=0;i<PEER_SLOTS;++i) {
            peer_send_t *s=p->sends+i;
            if (!s->key.id || !p_same(&s->key,&k)) continue;
            if (o->state!=FROZEN || !matches(o,k.gen,k.serial,k.bytes)) return false;
            /* Finish only the exact matching TRANSFER or QUERY while its
             * send slot is still live; WCP's completion runs synchronously.
             * Unexpected live ticket: fail closed and keep the slot frozen.
             * A naturally completed ticket does not gate custody. */
            if (will_wcp_ticket_pending(m->net,s->ticket) &&
                !will_wcp_retire_taken(m->net,s->ticket,msg)) return false;
            release_extent(m->managed,k.page,&o->ram); *o=(object_t){0};
            if (r->serial<=k.serial) { p_record(p,k.page,k.gen,k.target,k.serial+1); }
            p_hmerge(m,&k,true);
            *s=(peer_send_t){0};
            ++p->stats.taken; ++m->managed->stats.migration_count;
            ownership_wake(m); break;
        }
        return true; /* duplicates are harmless */
    }
    if (msg->type==WILL_WCP_P2P_TRANSFER) {
        if (msg->length!=PEER_H+4u+k.bytes || k.serial==UINT32_MAX) return false;
        peer_ack_t *a=NULL;
        for (unsigned i=0;i<PEER_RECEIPTS;++i) {
            peer_ack_t *q=p->acks+i;
            if (q->key.id && p_same(&q->key,&k)) { p_ack(m,q,now); return true; }
            if (!q->key.id) a=q;
        }
        if (!a) {
            /* Never overwrite an unconfirmed receipt. Drain one reliably. */
            for (unsigned i=0;i<PEER_RECEIPTS;++i)
                if (p->acks[i].announced && !p->acks[i].ticket) {
                    p_ack(m,p->acks+i,now); break;
                }
            return false;
        }
        if (!p_online(m) || r->gen!=k.gen || r->bytes!=k.bytes ||
            r->serial>k.serial || o->ram.data || move_by_page(m->managed,k.page)) return false;
        for (unsigned i=0;i<PEER_SLOTS;++i) {
            peer_wait_t *w=p->waits+i;
            if (!w->sent || !p_same(&w->key,&k) || !w->stage) continue;
            const uint8_t *bytes=msg->data+PEER_H+4;
            if (checksum(bytes,k.bytes)!=will_read_le(msg->data+PEER_H,4)) return false;
            if (!will_page_pool_store_staged(&m->managed->pool,k.page,w->stage,bytes,k.bytes)) return false;
            *o=(object_t){.ram={w->stage,k.bytes},.state=VALID,.generation=k.gen,.ownership=k.serial+1};
            will_page_pool_publish(&m->managed->pool,k.page);
            p_record(p,k.page,k.gen,m->local,k.serial+1); p_hmerge(m,&k,true);
            *a=(peer_ack_t){.key=k}; peer_wait_t done=*w; *w=(peer_wait_t){0};
            if (!will_wcp_confirm(m->net,done.ticket)) will_wcp_cancel(m->net,done.ticket);
            ++p->stats.published; ++m->managed->stats.migration_batches;
            m->managed->stats.migration_bytes+=k.bytes;
            /* Receipt and ownership are installed atomically before calling the
             * application. ACK never gates the callback and survives onward moves. */
            /* An optional early TAKEN uses the existing receipt. Only a
             * successful actual transport submission suppresses the fresh
             * explicit ACK; BUSY/error leaves that ACK in the ordinary path.
             * Replay duplicates still receive explicit ACK, and loss of a
             * TAKEN is recovered by the retained receipt and query. */
            if (will_wcp_taken_ack_enabled(net,k.source)) {
                p_ack(m,a,now);
                if (a->announced) will_wcp_taken_submitted(net);
            }
#ifdef WILL_FLOW_TRACE
            WFT_EVENT(WFT_PAGE_PUBLISH,WILL_WCP_P2P_TRANSFER,k.source,0,k.id,k.page,k.gen);
#endif
            p_notify(&done,now<done.deadline?WILL_OK:WILL_ERR_TIMEOUT);
            ownership_wake(m);
            return true;
        }
        return false;
    }
    if (!p_online(m) || r->gen!=k.gen || r->bytes!=k.bytes) return false;
    if (msg->type==WILL_WCP_P2P_REDIRECT) {
        if (msg->length!=PEER_H+5) return false;
        unsigned node=msg->data[PEER_H]; uint32_t ver=will_read_le(msg->data+PEER_H+1,4);
        if (!node || node>WILL_WCP_MAX_NODES || node==m->local || ver<=k.serial ||
            !(will_txn_view(m->txn)->roster&will_member_bit(node))) return false;
        for (unsigned i=0;i<PEER_SLOTS;++i) {
            peer_wait_t *w=p->waits+i;
            if (!w->sent || !p_same(&w->key,&k)) continue;
            if (++w->redirects>2*WILL_WCP_MAX_NODES) { p_drop(m,w,WILL_ERR_BUSY); return true; }
            if (ver<r->serial || will_peer_serial_order(k.serial,ver)!=1) return false;
            p_record(p,k.page,k.gen,node,ver); w->seek_due=p_after(now,3*PEER_RETRY_MS);
            if (!will_wcp_confirm(m->net,w->ticket)) will_wcp_cancel(m->net,w->ticket);
            w->ticket=0; w->sent=false; w->key.source=node; w->key.serial=ver;
            w->key.source_epoch=0; w->retry=now; ++p->stats.redirects; ownership_wake(m);
            return true;
        }
        return false;
    }
    if (msg->type!=WILL_WCP_P2P_ACQUIRE || msg->length!=PEER_H || k.serial==UINT32_MAX) return false;
    peer_send_t *s=NULL;
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        peer_send_t *q=p->sends+i;
        if (q->key.id && q->key.page==k.page) {
            if (!p_same(&q->key,&k)) return false;
            if (q->attempts && !q->delivered && q->query_issued && !q->reacquire_seen) {
                /* The requester may still need the bytes. Coalesce any
                 * further duplicate ACQUIRE while the query ticket drains. */
                q->reacquire_seen=true;
                q->retry=now;
                ownership_wake(m);
            }
            if (!will_wcp_ticket_pending(net,q->ticket) && now>=q->retry) {
                if (p_data(m,q,now) && will_wcp_peer_p2p_ack(net,k.target))
                    will_wcp_response_queued(net);
            }
            return true;
        }
        if (!q->key.id && i<(p->pipeline?PEER_SLOTS:PEER_LEGACY_SLOTS)) s=q;
    }
    if (r->serial>k.serial) {
        uint8_t b[PEER_H+5]; p_body(b,&k); b[PEER_H]=r->node; will_write_le(b+PEER_H+1,r->serial,4);
        bool queued=p_send(m,k.target,WILL_WCP_P2P_REDIRECT,k.id,b,sizeof(b),NULL,0)==WILL_WCP_OK;
        if (queued && will_wcp_peer_p2p_ack(net,k.target)) will_wcp_response_queued(net);
        return queued;
    }
    /* A new ACQUIRE by the old source for this same page requires
     * reserving its local extent, proving the old copy was released. */
    for (unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_ack_t *a=p->acks+i;
        if (!a->ticket && a->announced && a->key.page==k.page && a->key.source==k.target &&
            a->key.gen==k.gen && a->key.serial<k.serial && a->key.source_epoch==k.target_epoch)
            *a=(peer_ack_t){0};
    }
    if (p_locked(m,k.page) || p_retiring(m,k.page) || !s || r->node!=m->local || r->serial!=k.serial || o->state!=VALID ||
        !matches(o,k.gen,k.serial,k.bytes) || move_by_page(m->managed,k.page) ||
        (m->managed->pinned && m->managed->pin_page==k.page) ||
        will_gaddr_local_pending(m->directory,k.page)) return false;
#if defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    /* No source snapshot while a local guarded application scope is active. */
    if(will_fault_pinned(m,k.page)) return false;
#endif
    will_wcp_peer_limits_t caps;
    if (!will_wcp_peer_limits(net,k.target,&caps) || !caps.secure ||
        caps.max_message<PEER_H+4u+k.bytes) return false;
    /* Linearization of source revocation precedes even the first CRC read.
     * All later reads use the immutable service-private backing. */
    will_page_pool_freeze(&m->managed->pool,k.page); o->state=FROZEN;
    if(will_page_pool_single_page(&m->managed->pool,k.page)){
        *s=(peer_send_t){.key=k}; /* CRC only after filling private WCP reservation */
    }else{
        const uint8_t *frozen=will_page_pool_frozen_data(&m->managed->pool,k.page);
        if (!frozen || frozen!=o->ram.data) abort();
        *s=(peer_send_t){.key=k,.crc=checksum(frozen,k.bytes),.crc_ready=true};
    }
    if (p_data(m,s,now) && will_wcp_peer_p2p_ack(net,k.target)) will_wcp_response_queued(net);
    ownership_wake(m); return true;
}

static void p_seek(will_wdsm_memory_t *m,peer_wait_t *w,peer_hint_t *r,uint64_t now) {
    if (now<w->seek_due || !r->node || !r->bytes) return;
    if (w->probe_cursor>=WILL_WCP_MAX_NODES) {
        w->probe_cursor=0;
        w->seek_due=p_after(now,PEER_TTL_MS);
        return;
    }
    w->seek_due=p_after(now,PEER_RETRY_MS);
    const will_member_view_t *v=will_txn_view(m->txn);
    for (unsigned i=0;i<WILL_WCP_MAX_NODES;++i) {
        unsigned peer=w->probe_cursor++%WILL_WCP_MAX_NODES+1;
        if (peer==m->local || peer==r->node || !p_session(m,peer,v->epoch[peer])) continue;
        peer_key_t probe=w->key; probe.source=(uint8_t)peer; probe.source_epoch=v->epoch[peer];
        probe.bytes=r->bytes; probe.serial=r->serial;
        uint8_t b[PEER_H]; p_body(b,&probe);
        if (p_send(m,peer,WILL_WCP_P2P_LOCATE,probe.id,b,sizeof(b),NULL,0)==WILL_WCP_OK) {
            peer_evidence_t *ev=p_evidence(m->peer,&probe,true);
            if (ev) ev->asked|=will_member_bit(peer);
        }
        break;
    }
}
/* Reserve precisely the destination extent and one receipt, never a second
 * 4 KiB staging allocation. Early callers only pre-stage an already accepted
 * acquisition. No authority is published and no network request is issued here. */
static bool p_stage(will_wdsm_memory_t *m,peer_wait_t *w,uint64_t now,bool drain) {
    if (w->stage) return true;
    unsigned used=0;
    for (unsigned i=0;i<PEER_RECEIPTS;++i) used+=!!m->peer->acks[i].key.id;
    for (unsigned i=0;i<PEER_SLOTS;++i) used+=!!m->peer->waits[i].stage;
    if (used>=PEER_RECEIPTS) {
        if (drain && m->peer->receipt_wake && !w->sent) {
            w->receipt_blocked=true;
            ++m->peer->stats.receipt_waits;
        }
        if (drain) for (unsigned i=0;i<PEER_RECEIPTS;++i) {
            peer_ack_t *a=m->peer->acks+i;
            if (a->announced && !a->ticket) {p_ack(m,a,now);break;}
        }
        return false;
    }
    if (move_by_page(m->managed,w->key.page)) return false;
    w->stage=will_page_pool_reserve_full(&m->managed->pool,w->key.page);
    return w->stage!=NULL;
}
static void p_wait_poll(will_wdsm_memory_t *m,peer_wait_t *w,uint64_t now,bool admit_first) {
    if (!w->key.id) return;
    if (m->peer->quarantine[w->key.page/32] & (UINT32_C(1)<<(w->key.page%32))) {
        p_drop(m,w,WILL_ERR_REJECTED); return;
    }
    if (now>=w->deadline && !w->sent && !w->done) {p_drop(m,w,WILL_ERR_TIMEOUT);return;}
    if (now>=w->deadline && w->done) {
        if (!w->sent) { p_drop(m,w,WILL_ERR_TIMEOUT); return; }
        p_notify(w,WILL_ERR_TIMEOUT);
        /* An issued request might already have frozen the source. Detach the
         * user's callback but keep reconciling; never grant a second writer. */
    }
    if (now<w->retry) return;
    w->receipt_blocked=false; /* re-evaluate the actual blocking reason */
    /* Preserve the older same-peer request's first admission. Expiration
     * and quarantine above are independent, and already-in-flight retry
     * and recovery remain independent of the first-admission FIFO. */
    if (!admit_first && !w->sent) {
        w->retry=p_after(now,10);
        ++m->peer->stats.fifo_wait_deferred;
        return;
    }
    w->retry=p_after(now,PEER_RETRY_MS);
    if (!p_online(m)) return;
    peer_key_t *k=&w->key; peer_hint_t route=p_hint(m,k->page), *r=&route;
    if (r->gen && r->gen!=k->gen) { p_drop(m,w,WILL_ERR_STALE); return; }
    if (!r->node || !r->bytes) return;
    if (!w->sent && r->serial==UINT32_MAX) {p_drop(m,w,WILL_ERR_NO_SPACE);return;}
    p_seek(m,w,r,now);
    /* Location recovery is independent of a stalled ACQUIRE transport;
     * do not serialize alternate-owner probes behind the failed route. */
    if (will_wcp_ticket_pending(m->net,w->ticket)) return;
    w->ticket=0;
    if (r->node>WILL_WCP_MAX_NODES) { k->serial=r->serial; return; }
    if (!w->sent) {
        k->source=r->node; k->serial=r->serial; k->bytes=r->bytes;
        k->source_epoch=will_txn_view(m->txn)->epoch[k->source];
        if (k->source==m->local) {
            /* A directory entry without corresponding bytes is not authority. */
            return; /* fresh view/hint can discover a surviving token */
        }
    }
    if (!p_session(m,k->source,k->source_epoch)) {
        const will_member_view_t *v=will_txn_view(m->txn);
        if (w->sent && v->epoch[k->source] && v->epoch[k->source]!=k->source_epoch)
            w->sent=false; /* fenced old boot cannot send again; seek surviving custody */
        return;
    }
    will_wcp_peer_limits_t limits;
    if (!will_wcp_peer_limits(m->net,k->source,&limits) ||
        limits.max_message<PEER_H+4u+k->bytes) {
        if (!w->sent) p_drop(m,w,WILL_ERR_UNSUPPORTED);
        return;
    }
    if (!p_stage(m,w,now,true)) return;
    uint8_t b[PEER_H]; p_body(b,k);
    will_wcp_options_t opt={WILL_WCP_P0,true,k->id};
    if (will_wcp_send(m->net,k->source,WILL_WCP_P2P_ACQUIRE,b,sizeof(b),&opt,NULL,NULL,&w->ticket)==WILL_WCP_OK) {
        w->sent=true; ++m->peer->stats.acquired;
#ifdef WILL_FLOW_TRACE
        WFT_EVENT(WFT_PAGE_REQUEST,WILL_WCP_P2P_ACQUIRE,k->source,0,k->id,k->page,k->gen);
#endif
    } else w->retry=p_after(now,10);
}
static will_status_t p_acquire(will_wdsm_memory_t *m,will_mem_ref_t ref,uint16_t ms,
                               will_gaddr_done_t done,void *ctx) {
    will_page_id_t page; uint32_t off;
    uint64_t now=memory_now(m);
    if (!done || !ms || !ref.generation || !will_gaddr_locate(m->directory,ref.address,&page,&off) ||
        off || UINT64_MAX-now<ms) return WILL_ERR_INVALID;
    if (m->peer->quarantine[page/32]&(UINT32_C(1)<<(page%32))) return WILL_ERR_REJECTED;
    peer_hint_t route=p_hint(m,page), *r=&route; peer_wait_t *free_slot=NULL;
    if (r->gen && r->gen!=ref.generation) return WILL_ERR_STALE;
    if (r->node==m->local && p_live_object(m,page,ref.generation)) {
        if (p_locked(m,page) || m->managed->objects[page].state!=VALID || (m->managed->pinned &&
            m->managed->pin_page==page)) return WILL_ERR_BUSY;
        done(WILL_OK,page,ctx); return WILL_OK;
    }
    if(r->serial==UINT32_MAX)return WILL_ERR_NO_SPACE;
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        peer_wait_t *w=m->peer->waits+i;
        if (w->key.id && w->key.page==page) return WILL_ERR_BUSY;
        if (!w->key.id && i<(m->peer->pipeline?PEER_SLOTS:PEER_LEGACY_SLOTS) &&
            (!m->peer->fault_fifo || !free_slot)) free_slot=w;
    }
    if (!free_slot || m->managed->stopping) return WILL_ERR_BUSY;
    uint32_t id=p_id(m->peer); if (!id) return WILL_ERR_NO_SPACE;
    *free_slot=(peer_wait_t){.key={.page=page,.gen=ref.generation,.id=id,.target=m->local,
        .target_epoch=will_wcp_epoch(m->net)},.deadline=now+ms,.seek_due=p_after(now,3*PEER_RETRY_MS),.done=done,.ctx=ctx};
    /* Prepare a requested page while previous transfers drain. The usual
     * send path still rechecks route, generation, session, size, and lease. */
    if (m->peer->pipeline && r->gen==ref.generation && r->node && r->node!=m->local &&
        r->node<=WILL_WCP_MAX_NODES && r->bytes==WILL_POOL_PAGE_BYTES && p_online(m) &&
        !m->managed->objects[page].ram.data &&
        p_session(m,r->node,will_txn_view(m->txn)->epoch[r->node]) &&
        p_stage(m,free_slot,now,false)) ++m->peer->stats.pipeline_early_stages;
    ownership_wake(m); return WILL_OK;
}
/* Background receipt admission must not take a ready short-control slot.
 * No independent deadline: reconsider only on existing owner service.
 * All live reliable receipt tickets are serialized for this optional path. */
static void p_drain_history(will_wdsm_memory_t *m,uint64_t now) {
    peer_pages_t *p=m->peer;
    if (!p->receipt_drain || m->managed->stopping || !p_online(m)) return;
    bool active=false;
    unsigned used=0;
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        peer_wait_t *w=p->waits+i;
        used+=!!w->stage;
        active|=w->key.id && w->done && w->deadline>now && (w->stage || w->sent);
    }
    if (!active) return;
    peer_ack_t *candidate=NULL;
    for (unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_ack_t *a=p->acks+i;
        if (!a->key.id) continue;
        ++used;
        if (a->ticket) return;
        if (a->announced && !a->drain_attempted && a->retry==UINT64_MAX &&
            p_session(m,a->key.source,a->key.source_epoch) &&
            (!candidate || a->key.id<candidate->key.id)) candidate=a;
    }
    /* Only one free receipt remains: avoid early low-pressure cleanup and
     * let the original full-capacity demand path own mandatory draining. */
    if (used!=PEER_RECEIPTS-1 || !candidate) return;
    will_wcp_pressure_t q;
    if (!will_wcp_pressure_sample(m->net,&q) || !q.running || q.control_queued ||
        q.tx_free<2 || !will_wcp_background_control_ready(m->net) ||
        !will_wcp_control_credit_ready(m->net)) return;
    /* At most one early attempt per retained receipt. If no ticket was
     * accepted, retain its old idle state; pressure/QUERY still drains it. */
    candidate->drain_attempted=true;
    p_ack(m,candidate,now);
    if (candidate->ticket) {
        candidate->drain_ticket=true;
        ++p->stats.receipt_drains;
    } else candidate->retry=UINT64_MAX;
}
static void p_retire_poll(will_wdsm_memory_t *,uint64_t);
static void p_poll(will_wdsm_memory_t *m,uint64_t now) {
    peer_pages_t *p=m->peer;
    p_lease_poll(m,now);
    p_retire_poll(m,now);
    for (unsigned i=0;i<PEER_RECEIPTS;++i) {
        peer_ack_t *a=p->acks+i;
        if (a->key.id && !a->ticket) {
            /* A new source incarnation cannot retain or accept this receipt. */
            uint64_t seen=will_txn_view(m->txn)->epoch[a->key.source];
            if (seen && seen!=a->key.source_epoch) *a=(peer_ack_t){0};
            else if (now>=a->retry) p_ack(m,a,now);
        }
    }
    /* A newly free WCP payload slot can admit one already-frozen page
     * before its ordinary 10 ms BUSY backoff. Only an observed exhausted
     * large-payload quota followed by returned credit permits promotion;
     * P0 retains the fourth WCP payload and all regular send fairness. */
    bool unsent=false, promote=false;
    if (p->pipeline) {
        for (unsigned i=0;i<PEER_SLOTS;++i)
            unsent|=p->sends[i].key.id && !p->sends[i].attempts;
        will_wcp_pressure_t q;
        if (unsent && will_wcp_pressure_sample(m->net,&q) && q.running) {
            promote=p->pipeline_waiting_credit && q.large_free>1 &&
                    q.lane_depth[WILL_WCP_P1]<8 && q.tx_free;
            p->pipeline_waiting_credit=q.large_free<=1;
        } else p->pipeline_waiting_credit=false;
    }
    unsigned start=p->pipeline?p->pipeline_cursor:0;
    if (p->pipeline) p->pipeline_cursor=(uint8_t)((start+1)%PEER_SLOTS);
    /* The physical wait slot is a reusable capacity token. Nonwrapping
     * local transaction ids encode original application submission order.
     * Send-side fairness retains the old rotating cursor. */
    uint32_t order[PEER_SLOTS];unsigned ready=0;
    will_node_mask_t blocked=0;
    if(p->fault_fifo)for(unsigned i=0;i<PEER_SLOTS;++i){
        order[i]=p->waits[i].key.id;
        if(order[i])ready|=1u<<i;
    }
    for (unsigned j=0;j<PEER_SLOTS;++j) {
        unsigned i=(start+j)%PEER_SLOTS;
        peer_send_t *s=p->sends+i;
        if (s->key.id && !s->attempts && now<s->retry && promote) {
            promote=false;
            s->retry=now;
            ++p->stats.pipeline_credit_promotions;
        }
        if (s->key.id && now>=s->retry) { ++p->stats.frozen_retries; p_data(m,s,now); }
        if(!p->fault_fifo){
            p_wait_poll(m,p->waits+i,now,true);
            continue;
        }
        if(!ready)continue;
        int k=will_fault_fifo_pick(order,ready,PEER_SLOTS,false);
        if(k<0)abort();
        unsigned first=start;
        for(unsigned q=0;q<PEER_SLOTS;++q){
            first=(start+q)%PEER_SLOTS;
            if(ready&(1u<<first))break;
        }
        ready&=~(1u<<(unsigned)k);
        peer_wait_t *w=p->waits+k;
        if(w->key.id!=order[k])continue; /* callback consumed/reused slot */
        ++p->stats.fifo_wait_turns;
        if((unsigned)k!=first)++p->stats.fifo_wait_reordered;
        peer_hint_t route=p_hint(m,w->key.page);
        unsigned peer=route.node;
        bool known=peer && peer<=WILL_WCP_MAX_NODES && peer!=m->local;
        bool admit=w->sent || !known || !(blocked&will_member_bit(peer));
        p_wait_poll(m,w,now,admit);
        /* Block only later first requests to this known source. A waiting
         * unrelated peer is never head-of-line blocked, nor is an already
         * issued acquisition prevented from retransmitting or expiring. */
        if(w->key.id==order[k] && !w->sent){
            route=p_hint(m,w->key.page);peer=route.node;
            if(peer && peer<=WILL_WCP_MAX_NODES && peer!=m->local)
                blocked|=will_member_bit(peer);
        }
    }
    p_hpoll(m,now);
    p_drain_history(m,now);
}
static uint64_t p_due(const will_wdsm_memory_t *m) {
    const peer_pages_t *p=m->peer;
    uint64_t due=m->local==memory_leader(m)?p->probe_due:
        (p->keep_ticket?UINT64_MAX:p->keep_due);
    if (!due) due=UINT64_MAX;
    if(p->hints_needed && p->hint_deadline<due)due=p->hint_deadline;
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i) {
        const peer_retire_t *f=p->retires+i;
        if (f->key.id && f->retry<due) due=f->retry;
        if (f->done && f->deadline<due) due=f->deadline;
    }
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        const peer_wait_t *w=p->waits+i; const peer_send_t *s=p->sends+i;
        if (w->key.id && w->retry<due) due=w->retry;
        if (w->done && w->deadline<due) due=w->deadline;
        if (s->key.id && s->retry<due) due=s->retry;
    }
    for (unsigned i=0;i<PEER_RECEIPTS;++i) {
        const peer_ack_t *a=p->acks+i;
        if (a->key.id && !a->ticket && a->retry<due) due=a->retry;
    }
    return due;
}
bool will_mem_peer_pipeline(will_wdsm_memory_t *m,bool enabled) {
    if (!m || !m->peer || m->managed->stopping) return false;
    peer_pages_t *p=m->peer;
    for (unsigned i=0;i<PEER_SLOTS;++i)
        if (p->waits[i].key.id || p->sends[i].key.id) return false;
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (p->retires[i].key.id) return false;
    p->pipeline=enabled;
    p->pipeline_waiting_credit=false;
    p->pipeline_cursor=0;
    return true;
}
bool will_mem_peer_receipt_wake(will_wdsm_memory_t *m,bool enabled) {
    if (!m || !m->peer || m->managed->stopping) return false;
    peer_pages_t *p=m->peer;
    if (p->receipt_wake==enabled) return true;
    for (unsigned i=0;i<PEER_SLOTS;++i)
        if (p->waits[i].key.id || p->sends[i].key.id) return false;
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (p->retires[i].key.id) return false;
    p->receipt_wake=enabled;
    return true;
}
bool will_mem_peer_receipt_drain(will_wdsm_memory_t *m,bool enabled) {
    if (!m || !m->peer || m->managed->stopping) return false;
    peer_pages_t *p=m->peer;
    if (p->receipt_drain==enabled) return true;
    for (unsigned i=0;i<PEER_SLOTS;++i)
        if (p->waits[i].key.id || p->sends[i].key.id) return false;
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (p->retires[i].key.id) return false;
    p->receipt_drain=enabled;
    return true;
}
bool will_mem_peer_receipt_proof(will_wdsm_memory_t *m,bool enabled) {
    if (!m || !m->peer || m->managed->stopping) return false;
    peer_pages_t *p=m->peer;
    if (p->receipt_proof==enabled) return true;
    for (unsigned i=0;i<PEER_SLOTS;++i)
        if (p->waits[i].key.id || p->sends[i].key.id) return false;
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (p->retires[i].key.id) return false;
    p->receipt_proof=enabled;
    return true;
}
bool will_mem_peer_fault_fifo(will_wdsm_memory_t *m,bool enabled){
    if(!m || !m->peer || m->managed->stopping)return false;
    peer_pages_t *p=m->peer;
    if(p->fault_fifo==enabled)return true;
    for(unsigned i=0;i<PEER_SLOTS;++i)
        if(p->waits[i].key.id || p->sends[i].key.id)return false;
    for(unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if(p->retires[i].key.id)return false;
#if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(!will_fault_fifo_set(m,enabled))return false;
#endif
    p->fault_fifo=enabled;
    return true;
}
bool will_mem_peer_fault_fifo_enabled(const will_wdsm_memory_t *m){
    return m && m->peer && m->peer->fault_fifo;
}
bool will_wdsm_peer_stats(const will_wdsm_memory_t *m,will_wdsm_peer_stats_t *out) {
    if (!m || !m->peer || !out) return false;
    *out=m->peer->stats; out->online=p_online(m);
    out->local_hint_digest=m->peer->hint_digest;
    out->leader_hint_digest=m->local==memory_leader(m)?m->peer->hint_digest:m->peer->hint_leader_digest;
    if(m->local==memory_leader(m))out->hint_checkpoint=m->peer->hint_revision;
    out->hints_match=out->online&&out->local_hint_digest==out->leader_hint_digest;
    if (!out->online) out->directory_matches=false; /* disconnected cannot certify freshness */
    out->online_until=m->local==memory_leader(m)?UINT64_MAX:m->peer->until;
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        out->waiting+=!!m->peer->waits[i].key.id;
        out->frozen+=!!m->peer->sends[i].key.id;
        out->receipt_staged+=!!m->peer->waits[i].stage;
    }
    for (unsigned i=0;i<PEER_RECEIPTS;++i)
        out->receipt_occupied+=!!m->peer->acks[i].key.id;
    for (unsigned i=0;i<(WILL_TXN_RESOURCES+31)/32;++i)
        out->quarantined+=__builtin_popcount(m->peer->quarantine[i]);
    return true;
}
static const will_wcp_type_t p_types[]={WILL_WCP_P2P_TAKEN_QUERY,WILL_WCP_PAGE_LEASE,WILL_WCP_P2P_ACQUIRE,
    WILL_WCP_P2P_TRANSFER,WILL_WCP_P2P_TAKEN,WILL_WCP_P2P_REDIRECT,WILL_WCP_P2P_LOCATE,WILL_WCP_P2P_LOCATION,WILL_WCP_HINT_SYNC,WILL_WCP_HINT_REPLY};
static bool p_start(will_wdsm_memory_t *m) {
    if (!will_txn_peer_pages(m->txn)) return true;
    if (!m->managed->pooled || !will_wcp_secure(m->net)) return false;
#ifdef ESP_PLATFORM
    /* The 256 checkpoint records are metadata, not driver DMA buffers. Keep
     * internal SRAM for Wi-Fi when the ordinary pool has external PSRAM. */
    m->peer=heap_caps_calloc(1,sizeof(*m->peer),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!m->peer)
#endif
        m->peer=calloc(1,sizeof(*m->peer));
    if (!m->peer) return false;
#ifdef CONFIG_WILL_WDSM_FAULT_FIFO
    m->peer->fault_fifo=true;
#endif
#ifdef CONFIG_WILL_WDSM_RECEIPT_WAKE
    m->peer->receipt_wake=true;
#endif
#if defined(CONFIG_WILL_WDSM_RECEIPT_PROOF) && CONFIG_WILL_WDSM_RECEIPT_PROOF
    m->peer->receipt_proof=true;
#endif
    for (unsigned i=0;i<sizeof(p_types)/sizeof(p_types[0]);++i)
        if (!will_wcp_register(m->net,p_types[i],p_receive,m)) {
            while (i) will_wcp_register(m->net,p_types[--i],NULL,NULL);
            free(m->peer); m->peer=NULL; return false;
        }
    will_wcp_page_mode(m->net,true);
    will_gaddr_route_hook(m->directory,p_overlay,m);
    return true;
}
static void p_stop(will_wdsm_memory_t *m) {
    if (!m->peer) return;
    will_wcp_page_mode(m->net,false);
    will_wcp_cancel(m->net,m->peer->keep_ticket);
    will_gaddr_route_hook(m->directory,NULL,NULL);
    for (unsigned i=0;i<sizeof(p_types)/sizeof(p_types[0]);++i)
        will_wcp_register(m->net,p_types[i],NULL,NULL);
    for (unsigned i=0;i<PEER_SLOTS;++i) {
        if (m->peer->waits[i].key.id) p_drop(m,m->peer->waits+i,WILL_ERR_CANCELLED);
        will_wcp_cancel(m->net,m->peer->sends[i].ticket);
    }
    for (unsigned i=0;i<PEER_RECEIPTS;++i)
        will_wcp_cancel(m->net,m->peer->acks[i].ticket);
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i) {
        peer_retire_t *f=m->peer->retires+i;
        if (f->done) f->done(WILL_ERR_CANCELLED,f->key.page,f->ctx);
    }
    free(m->peer); m->peer=NULL;
}

/* FREE is deliberately not on the migration fast path. Only the live token
 * carrier can irrevocably retire it; the current owner requests the
 * normal all-member durable FREE. Repeating an intent never creates a token. */
static peer_retire_t *p_free_retire(will_wdsm_memory_t *m) {
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i)
        if (!m->peer->retires[i].key.id) return m->peer->retires+i;
    return NULL;
}
static will_status_t p_free_away(will_wdsm_memory_t *m,uint8_t pg,
        const will_page_entry_t *e,const will_page_entry_t *anchor,uint16_t ms,
        will_gaddr_done_t done,void *ctx) {
    uint64_t now=memory_now(m); peer_retire_t *slot;
    if (!done || !ms || UINT64_MAX-now<ms) return WILL_ERR_INVALID;
    if (!p_online(m)) return WILL_ERR_OFFLINE;
    if (p_retiring(m,pg) || !(slot=p_free_retire(m)) || move_by_page(m->managed,pg) ||
        (m->managed->pinned && m->managed->pin_page==pg)) return WILL_ERR_BUSY;
    object_t *o=&m->managed->objects[pg];
    if (o->state!=VALID || !matches(o,e->generation,e->ownership,e->bytes) ||
        anchor->generation!=e->generation || anchor->bytes!=e->bytes || !anchor->owner)
        return WILL_ERR_STALE;
    uint32_t id=p_id(m->peer); if (!id) return WILL_ERR_NO_SPACE;
    *slot=(peer_retire_t){.key={.page=pg,.id=id,.source=m->local,.target=memory_leader(m),
        .source_epoch=will_wcp_epoch(m->net),.target_epoch=will_txn_view(m->txn)->epoch[memory_leader(m)],
        .gen=e->generation,.serial=e->ownership,.bytes=(uint16_t)e->bytes},
        .deadline=now+ms,.done=done,.ctx=ctx};
    will_page_pool_freeze(&m->managed->pool,pg); o->state=FROZEN;
    ownership_wake(m); return WILL_OK;
}
static void p_retire_decided(will_status_t status,will_page_id_t pg,void *ctx) {
    (void)status; (void)pg; (void)ctx; /* poll observes the committed generation */
}
static void p_retire_poll(will_wdsm_memory_t *m,uint64_t now) {
    for (unsigned i=0;i<PEER_LEGACY_SLOTS;++i) {
        peer_retire_t *f=m->peer->retires+i; peer_key_t *k=&f->key;
        if (!k->id) continue;
        will_page_entry_t e={0};
        bool known=will_gaddr_anchor(m->directory,k->page,&e)==WILL_OK;
        if (known && (e.generation>k->gen || (e.generation==k->gen && !e.owner && !e.bytes))) {
            peer_retire_t old=*f; *f=(peer_retire_t){0};
            if (old.done) old.done(WILL_OK,old.key.page,old.ctx);
            continue;
        }
        if (f->done && now>=f->deadline) {
            will_gaddr_done_t cb=f->done; void *ctx=f->ctx;
            f->done=NULL; f->ctx=NULL; cb(WILL_ERR_TIMEOUT,k->page,ctx);
        }
        if (now<f->retry) continue;
        f->retry=p_after(now,PEER_RETRY_MS);
        if (!known || !p_online(m) || !p_session(m,k->source,k->source_epoch)) continue;
        if (e.state==WILL_PAGE_OWNED && e.generation==k->gen &&
            e.bytes==k->bytes && !will_gaddr_local_pending(m->directory,k->page)) {
            will_gaddr_change(m->directory,k->page,WILL_ADDR_FREE,e.bytes,&e,1200,p_retire_decided,NULL);
        }
    }
}
will_status_t will_mem_peer_lock(will_wdsm_memory_t *m,will_mem_ref_t ref,bool locked) {
    if(!range_guarded(m)&&fixture_ref(m,ref))return WILL_ERR_UNSUPPORTED;
    will_page_id_t pg; uint32_t off;
    if (!m || !m->peer || !ref.generation || !will_gaddr_locate(m->directory,ref.address,&pg,&off) || off)
        return WILL_ERR_INVALID;
    if (!p_online(m)) return WILL_ERR_OFFLINE;
    if (m->peer->quarantine[pg/32]&(UINT32_C(1)<<(pg%32))) return WILL_ERR_REJECTED;
    peer_hint_t route=p_hint(m,pg), *r=&route; object_t *o=&m->managed->objects[pg];
    if (r->gen!=ref.generation || r->node!=m->local || o->state!=VALID ||
        !matches(o,r->gen,r->serial,r->bytes)) return WILL_ERR_REJECTED;
    #if defined(CONFIG_WILL_PMA_WINDOW) || defined(CONFIG_WILL_TEST_DUAL_GUARD) || defined(CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    if(will_fault_pinned(m,pg))return WILL_ERR_BUSY;
#endif
    if (p_retiring(m,pg) || move_by_page(m->managed,pg) ||
        (m->managed->pinned && m->managed->pin_page==pg) ||
        will_gaddr_local_pending(m->directory,pg))
        return WILL_ERR_BUSY;
    uint32_t mask=UINT32_C(1)<<(pg%32);
    if (locked) {
        if (!will_page_pool_revoke(&m->managed->pool,pg)) return WILL_ERR_IO;
        m->peer->locks[pg/32]|=mask;
    } else m->peer->locks[pg/32]&=~mask;
    ownership_wake(m); return WILL_OK;
}
