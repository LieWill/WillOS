/* Faults are applied to actual serialized WCP frames. No ownership rules are
 * implemented by this harness: the production WCP/member/txn/WDSM run on all nine. */
static struct {
    bool active, random, separate, block_hintplane, block_taken_observers, skip_last, skip_once, captured;
    uint64_t ping_frames, grant_frames, grant_payload, grant_air, hint_frames, hint_air;
    uint64_t frames, bytes, type_frames[256], type_bytes[256];
    unsigned cuts, cut_drops, forced, lost, delayed, dup, snapshots, transitions;
    unsigned cut, type, src, dst, capture_type;
    uint32_t rng, seed;
    unsigned cap_src, cap_dst, cap_count, cap_total;
    uint32_t cap_sequence;
    uint64_t cap_mask;
    packet_t held[64];
} nf;
static void nine_observe(void);
static uint32_t nine_rand(void) {
    nf.rng=nf.rng*UINT32_C(1664525)+UINT32_C(1013904223);
    return nf.rng;
}
static bool nine_cut_link(unsigned src,unsigned dst) {
    if (!nf.active || !nf.cut) return false;
    bool a=(nf.cut&(1u<<(src-1)))!=0, b=(nf.cut&(1u<<(dst-1)))!=0;
    return nf.separate ? a||b : a!=b;
}
static bool nine_drop(const will_wcp_header_t *h,const uint8_t *data,size_t length) {
    if (!nf.active) return false;
    ++nf.frames; nf.bytes += length; ++nf.type_frames[h->type]; nf.type_bytes[h->type] += length;
    if (h->type==WILL_WCP_HINT_SYNC || h->type==WILL_WCP_HINT_REPLY) {
        ++nf.hint_frames;nf.hint_air+=length;
        if(nf.block_hintplane){++nf.forced;return true;}
    }
    if (h->type==WILL_WCP_PAGE_LEASE) {
        assert(h->count==1);
        if(h->length==16) ++nf.ping_frames;
        else {assert(h->length==60);++nf.grant_frames;nf.grant_payload+=h->length;nf.grant_air+=length;}
    }
    if (h->type==nf.capture_type && (!nf.cap_src || nf.cap_src==h->src) &&
        (!nf.cap_dst || !h->dst || nf.cap_dst==h->dst)) {
        if (!nf.captured) {
            nf.cap_sequence=h->sequence; nf.cap_src=h->src; nf.cap_dst=h->dst;
            nf.cap_count=0; nf.cap_mask=0; nf.cap_total=h->count; nf.captured=true;
        }
        if(h->sequence==nf.cap_sequence && h->count==nf.cap_total &&
           !(nf.cap_mask&(UINT64_C(1)<<h->fragment))) {
            packet_t *p=nf.held+h->fragment;
            *p=(packet_t){.src=h->src,.dst=h->dst,.length=length};
            memcpy(p->data,data,length);nf.cap_mask|=UINT64_C(1)<<h->fragment;++nf.cap_count;
        }
    }
    if (h->dst && nine_cut_link(h->src,h->dst)) { ++nf.cut_drops; return true; }
    if (nf.type && h->type==nf.type && (!nf.src||nf.src==h->src) && (!nf.dst||nf.dst==h->dst)
        && (!nf.skip_last||h->fragment+1==h->count)) {
        ++nf.forced; if(nf.skip_once) nf.type=0; return true;
    }
    if (nf.random && h->type>=WILL_WCP_STATUS && nine_rand()%100<7) { ++nf.lost; return true; }
    return false;
}
static void nine_delay(packet_t *p,const will_wcp_header_t *h) {
    if (!nf.active||!nf.random||h->type<WILL_WCP_STATUS) return;
    if (nine_rand()%8==0) { p->due+=1+nine_rand()%68; ++nf.delayed; }
    if (nine_rand()%20==0 && count+2<sizeof(packets)/sizeof(packets[0])) {
        packet_t copy=*p; copy.due+=1+nine_rand()%101; packets[count++]=copy; ++nf.dup;
    }
}
