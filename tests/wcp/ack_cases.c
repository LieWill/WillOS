#include "../../firmware/components/will_net/src/net_internal.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <stdio.h>

typedef struct {
    struct { size_t n; uint8_t bytes[WILL_WCP_MAX_FRAME]; } frames[32];
    unsigned count, completed, rejected, received, max_frames;
    uint64_t clock;
    bool block_piggy;
} link_t;

static bool sign_frame(void *ctx, const uint8_t *key, size_t key_length,
                       const uint8_t *data, size_t length, uint8_t digest[32]) {
    (void)ctx;
    unsigned written;
    return HMAC(EVP_sha256(), key, (int)key_length, data, length, digest,
                &written) && written == 32;
}
static will_wcp_status_t capture(void *ctx, const uint8_t address[6],
                                 const uint8_t *data, size_t n) {
    (void)address;
    link_t *link = ctx;
    will_wcp_header_t h;size_t hdr;
    if(link->block_piggy&&will_wcp_inspect(data,n,&h,&hdr)&&(h.flags&WILL_WCP_PIGGYBACK))
        return WILL_WCP_BUSY;
    assert(link->count < 32 && n <= WILL_WCP_MAX_FRAME);
    link->frames[link->count].n = n;
    memcpy(link->frames[link->count++].bytes, data, n);
    return WILL_WCP_OK;
}
static bool can_capture(void *ctx) {
    link_t *link = ctx;
    return !link->max_frames || link->count < link->max_frames;
}
static will_wcp_t *endpoint(link_t *link, uint8_t id) {
    will_wcp_t *w = calloc(1, sizeof(*w));
    assert(w);
    uint8_t other = 3 - id;
    w->config = (net_config_t){.local_id = id, .epoch = 1, .secure = true,
        .retry_ms = 100, .transport = {.send = capture, .hmac = sign_frame, .ctx = link,
                                     .can_send = can_capture}};
    w->running = true;
    w->frame_limit = 1470;
    w->peers[other].config.id = other;
    w->peers[other].config.mac[5] = other;
    w->peers[other].status = (will_wcp_node_status_t){.online = true, .compact = true,
        .frame_limit = 1470, .epoch = 1};
    return w;
}
static void deliver_frame(link_t *link, unsigned i, will_wcp_t *to) {
    uint8_t mac[6] = {0};
    mac[5] = 3 - to->config.local_id;
    will_wcp_receive(to, mac, link->frames[i].bytes, link->frames[i].n);
}
static bool accept_echo(will_wcp_t *w, const will_wcp_message_t *msg, void *ctx) {
    (void)w;
    (void)msg;
    ++((link_t *)ctx)->received;
    return true;
}
static void complete_ack(will_wcp_status_t status, void *ctx) {
    link_t *link = ctx;
    if (status == WILL_WCP_OK)
        ++link->completed;
    else if (status == WILL_WCP_REJECTED)
        ++link->rejected;
    else
        assert(false);
}
static void enqueue_echo(will_wcp_t *w, uint32_t transaction, uint8_t lane,
                         link_t *link) {
    const will_wcp_options_t options = {lane, true, transaction};
    uint8_t payload = 0;
    assert(will_wcp_send(w, 2, WILL_WCP_ECHO, &payload, 1, &options,
                         complete_ack, link, NULL) == WILL_WCP_OK);
}

static void test_quiet_window(void) {
    static uint8_t page[4096];
    const will_wcp_options_t options = {WILL_WCP_P2, true, 17};
    /* First run is clean, then drop each fragment in turn. Lose the progress
     * report and first terminal ACK as well in the recovery cases. */
    for (int missing = -1; missing < 3; ++missing) {
        link_t a = {0}, b = {0};
        will_wcp_t *sender = endpoint(&a, 1), *receiver = endpoint(&b, 2);
        sender->adaptive = receiver->adaptive = true;
        sender->config.retry_ms = receiver->config.retry_ms = 60;
        sender->config.heartbeat_ms = receiver->config.heartbeat_ms = 1000;
        sender->peers[2].next_probe = receiver->peers[1].next_probe = 1000;
        assert(will_wcp_register(receiver, WILL_WCP_ECHO, accept_echo, &b));
        assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, page, sizeof(page),
                            &options, complete_ack, &a, NULL) == WILL_WCP_OK);
        will_wcp_flush(sender);
        assert(a.count == 3);
        for (unsigned t = 3; t <= 9; ++t) {
            will_wcp_poll(receiver, t);
            if (!(t % 3) && (int)(t / 3 - 1) != missing)
                deliver_frame(&a, t / 3 - 1, receiver);
            will_wcp_flush(receiver);
        }
        if (missing < 0) {
            printf("quiet_window: clean_fragments=3 physical_reply_frames=%u\n", b.count);
            assert(b.count == 1 && b.received == 1);
            deliver_frame(&b, 0, sender);
            assert(a.completed == 1);
        } else {
            unsigned before = b.count;
            will_wcp_poll(receiver, missing == 2 ? 14 : 10);
            assert(b.count || before);
            assert(!b.received && !a.completed);
            /* No report delivered. Original retransmission budget repairs
             * the absent fragment; losing its terminal ACK is also safe. */
            will_wcp_poll(sender, 60);
            assert(a.count == 6);
            will_wcp_poll(receiver, 63);
            deliver_frame(&a, 3 + (unsigned)missing, receiver);
            will_wcp_flush(receiver);
            assert(b.received == 1 && !a.completed);
            will_wcp_poll(sender, 180);
            assert(a.count == 9);
            will_wcp_poll(receiver, 183);
            deliver_frame(&a, 6, receiver);
            will_wcp_flush(receiver);
            deliver_frame(&b, b.count - 1, sender);
            assert(b.received == 1 && a.completed == 1);
        }
        free(sender);
        free(receiver);
    }
    /* Non-adaptive timeout budgets and messages that exceed the six-frame
     * send window retain the 4 ms initial feedback. */
    for (unsigned multi = 0; multi < 2; ++multi) {
        link_t a = {0}, b = {0};
        will_wcp_t *sender = endpoint(&a, 1), *receiver = endpoint(&b, 2);
        sender->config.heartbeat_ms = receiver->config.heartbeat_ms = 1000;
        sender->peers[2].next_probe = receiver->peers[1].next_probe = 1000;
        if (multi) {
            sender->adaptive = receiver->adaptive = true;
            sender->frame_limit = receiver->frame_limit = 500;
            sender->peers[2].status.frame_limit = receiver->peers[1].status.frame_limit = 500;
        }
        assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, page, sizeof(page),
                            &options, complete_ack, &a, NULL) == WILL_WCP_OK);
        will_wcp_flush(sender);
        will_wcp_poll(receiver, 3);
        deliver_frame(&a, 0, receiver);
        will_wcp_poll(receiver, 7);
        assert(b.count == 1);
        free(sender);
        free(receiver);
    }
}

void test_ack_batch(void) {
    test_quiet_window();
    link_t a = {0}, b = {0};
    will_wcp_t *sender = endpoint(&a, 1), *receiver = endpoint(&b, 2);
    assert(will_wcp_register(receiver, WILL_WCP_ECHO, accept_echo, &b));
    for (unsigned i = 0; i < 5; ++i)
        enqueue_echo(sender, i + 1, i % 3, &a);
    will_wcp_flush(sender);
    assert(a.count == 5);
    for (unsigned i = 5; i; --i)
        deliver_frame(&a, i - 1, receiver);
    assert(b.received == 5);
    will_wcp_flush(receiver);
    printf("ack_batch: accepted=5 physical_ack_frames=%u\n", b.count);
    assert(b.count == 1);
    /* Lose the first aggregate. Replayed requests get ACKs without a
     * second handler invocation, even reordered. */
    for (unsigned i = 0; i < 5; ++i)
        deliver_frame(&a, i, receiver);
    will_wcp_flush(receiver);
    assert(b.received == 5 && b.count == 2);

    /* Valid HMAC but malformed second entry: reject the entire aggregate. */
    uint8_t bad[10] = {WILL_WCP_P0, 1, 0, 0, 0, 9, 1, 0, 0, 0};
    will_wcp_header_t malformed = {.type = WILL_WCP_ACK, .target_epoch = 1,
        .sequence = 99, .transaction = 1, .count = 1, .length = sizeof(bad)};
    assert(net_emit(receiver, &receiver->peers[1], &malformed, bad) == WILL_WCP_OK);
    deliver_frame(&b, 2, sender);
    assert(!a.completed);
    deliver_frame(&b, 1, sender);
    assert(a.completed == 5 && !a.rejected);
    deliver_frame(&b, 0, sender);
    deliver_frame(&b, 1, sender);
    assert(a.completed == 5);

    /* An unsent next request must not be completed by an aggregate. */
    enqueue_echo(sender, 100, WILL_WCP_P0, &a);
    uint8_t unsent[10] = {WILL_WCP_P0, 3, 0, 0, 0, WILL_WCP_P2, 2, 0, 0, 0};
    malformed.transaction = 3;
    assert(net_emit(receiver, &receiver->peers[1], &malformed, unsent) == WILL_WCP_OK);
    deliver_frame(&b, 3, sender);
    assert(a.completed == 5);

    /* A rejected handler also coalesces independent NACKs. */
    assert(will_wcp_register(receiver, WILL_WCP_ECHO, NULL, NULL));
    for (unsigned i = 0; i < 4; ++i)
        enqueue_echo(sender, 101 + i, i % 3, &a);
    will_wcp_flush(sender);
    assert(a.count == 10);
    for (unsigned i = 5; i < 10; ++i)
        deliver_frame(&a, i, receiver);
    unsigned before = b.count;
    will_wcp_flush(receiver);
    assert(b.count == before + 1);
    deliver_frame(&b, before, sender);
    assert(a.rejected == 5 && a.completed == 5);

    /* An ACK list must not complete a fragmented request with unsent parts. */
    static uint8_t large[4096];
    will_wcp_options_t opt = {WILL_WCP_P1, true, 200};
    assert(will_wcp_send(sender, 2, WILL_WCP_ECHO, large, sizeof(large), &opt,
                         complete_ack, &a, NULL) == WILL_WCP_OK);
    a.max_frames = a.count + 1;
    will_wcp_flush(sender);
    assert(a.count == a.max_frames);
    size_t header;
    will_wcp_header_t part;
    assert(will_wcp_inspect(a.frames[a.count - 1].bytes, a.frames[a.count - 1].n,
                            &part, &header) && part.count > 1);
    uint8_t partial[10] = {WILL_WCP_P1, 0, 0, 0, 0, WILL_WCP_P0, 1, 0, 0, 0};
    will_wcp_write_le(partial + 1, part.sequence, 4);
    malformed.transaction = part.sequence;
    assert(net_emit(receiver, &receiver->peers[1], &malformed, partial) == WILL_WCP_OK);
    deliver_frame(&b, b.count - 1, sender);
    assert(a.completed == 5 && a.rejected == 5);

    /* Pending selective reports merge monotonically, then a terminal ACK
     * replaces the still-unsent report without waiting or adding a frame. */
    uint8_t window[9] = {WILL_WCP_P1};
    will_wcp_write_le(window + 1, 1, 8);
    assert(net_control(receiver, 1, WILL_WCP_WINDOW, 1, part.sequence, window, 9));
    will_wcp_write_le(window + 1, 4, 8);
    assert(net_control(receiver, 1, WILL_WCP_WINDOW, 1, part.sequence, window, 9));
    assert(receiver->control_count == 1);
    assert(will_wcp_read_le(receiver->control[receiver->control_cursor].data + 1, 8) == 5);
    assert(net_control(receiver, 1, WILL_WCP_ACK, 1, part.sequence, window, 1));
    assert(receiver->control_count == 1 &&
           receiver->control[receiver->control_cursor].type == WILL_WCP_ACK);
    free(sender);
    free(receiver);
}

/* Negotiated feedback carriers preserve the existing frame and callback
 * contracts. Tests below exercise real auth/serialization, not mocks of it. */
static void piggy_on(will_wcp_t *a, will_wcp_t *b) {
    a->config.piggyback = b->config.piggyback = true;
    a->peers[2].status.piggyback = b->peers[1].status.piggyback = true;
    a->config.heartbeat_ms = b->config.heartbeat_ms = 1000;
    a->peers[2].next_probe = b->peers[1].next_probe = 1000;
}
static bool piggy_request(will_wcp_t *w, const will_wcp_message_t *m, void *ctx) {
    (void)w;
    link_t *link=ctx;
    /* Terminal confirmation of the previous response precedes handler. */
    assert(link->completed == 1);
    assert(m->length == 3 && !memcmp(m->data,"req",3));
    ++link->received;
    return true;
}
static bool packed_frame(link_t *l,unsigned i,will_wcp_type_t type, size_t len) {
    will_wcp_header_t h;size_t header;
    assert(will_wcp_inspect(l->frames[i].bytes,l->frames[i].n,&h,&header));
    assert(l->frames[i].n <= WILL_WCP_MAX_FRAME);
    return h.type==type && (h.flags&WILL_WCP_PIGGYBACK) && h.length==len;
}
static void piggy_response(will_wcp_t *s,link_t *a,will_wcp_t *r,link_t *b) {
    static uint8_t bytes[4096];
    const will_wcp_options_t options={WILL_WCP_P2,true,11};
    assert(will_wcp_register(r,WILL_WCP_CODE_DATA,accept_echo,b));
    assert(will_wcp_send(s,1,WILL_WCP_CODE_DATA,bytes,sizeof bytes,&options,complete_ack,a,NULL)==WILL_WCP_OK);
    will_wcp_flush(s);
    assert(a->count==3);
    for(unsigned i=0;i<a->count;i++)deliver_frame(a,i,r);
    assert(b->received==1 && r->control_count==1 && !a->completed);
}
static uint64_t actual_clock(void *ctx){return ((link_t*)ctx)->clock;}
static void piggy_delayed_clock(bool busy){
    link_t a={0},b={.clock=20};will_wcp_t*s=endpoint(&a,2),*r=endpoint(&b,1);
    piggy_on(r,s);
    r->config.transport.deadline_now_ms=actual_clock;
    piggy_response(s,&a,r,&b);
    /* Logical owner clock is still zero while actual receive enqueue is t=20. */
    assert(r->control[r->control_cursor].hold_until==22);
    will_wcp_advance(r,20);will_wcp_flush(r);assert(!b.count);
    const will_wcp_options_t op={WILL_WCP_P1,true,9};
    assert(will_wcp_send(r,2,WILL_WCP_CODE_REQ,"req",3,&op,NULL,NULL,NULL)==WILL_WCP_OK);
    b.clock=21;b.block_piggy=busy;
    will_wcp_advance(r,21);will_wcp_flush(r);
    if(busy){
        /* Failed carrier submission cannot consume or indefinitely hold feedback. */
        will_wcp_header_t h;size_t hdr;
        assert(b.count==2&&will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hdr)&&h.type==WILL_WCP_ACK);
        assert(!r->stats.piggyback_tx);
        deliver_frame(&b,0,s);assert(a.completed==1);
    }else{
        assert(b.count==1&&packed_frame(&b,0,WILL_WCP_CODE_REQ,9));
        deliver_frame(&b,0,s);assert(a.completed==1);
    }
    free(s);free(r);
}
static void piggy_exchange(bool lose) {
    link_t a={0},b={0};
    will_wcp_t *s=endpoint(&a,2), *r=endpoint(&b,1);
    piggy_on(r,s);
    piggy_response(s,&a,r,&b);
    assert(net_piggy_idle_hold(r));
    will_wcp_flush(r);assert(!b.count);
    assert(will_wcp_register(s,WILL_WCP_CODE_REQ,piggy_request,&a));
    const will_wcp_options_t op={WILL_WCP_P1,true,12};
    assert(will_wcp_send(r,2,WILL_WCP_CODE_REQ,"req",3,&op,complete_ack,&b,NULL)==WILL_WCP_OK);
    will_wcp_flush(r);assert(b.count==1 && packed_frame(&b,0,WILL_WCP_CODE_REQ,9));
    assert(r->stats.piggyback_tx==1 && r->stats.piggyback_ack_items==1 && !r->control_count);
    if(lose){
        will_wcp_advance(r,100);will_wcp_flush(r);
        assert(b.count==2 && packed_frame(&b,1,WILL_WCP_CODE_REQ,9));
        assert(!memcmp(b.frames[0].bytes,b.frames[1].bytes,b.frames[0].n));
        assert(r->stats.piggyback_reused==1);
    }
    deliver_frame(&b,lose?1:0,s);
    assert(a.completed==1&&a.received==1&&s->stats.piggyback_rx==1);
    deliver_frame(&b,lose?1:0,s); /* retry cannot repeat the business effect or ACK another slot */
    assert(a.completed==1&&a.received==1&&s->stats.piggyback_rx==2);
    unsigned old=a.count;will_wcp_flush(s);assert(a.count>old);
    for(unsigned i=old;i<a.count;i++)deliver_frame(&a,i,r);
    assert(b.completed==1);
    free(s);free(r);
}
static void piggy_fallback(bool full,bool legacy) {
    link_t a={0},b={0};will_wcp_t *s=endpoint(&a,2), *r=endpoint(&b,1);
    piggy_on(r,s);
    if(legacy){r->peers[2].status.piggyback=false;s->config.piggyback=false;}
    piggy_response(s,&a,r,&b);
    if(full) {
        static uint8_t max[1442];const will_wcp_options_t op={WILL_WCP_P1,true,12};
        assert(will_wcp_send(r,2,WILL_WCP_ECHO,max,sizeof max,&op,NULL,NULL,NULL)==WILL_WCP_OK);
    }
    will_wcp_flush(r);
    if(!full&&!legacy) {
        assert(!b.count && will_wcp_next_deadline(r)==PIGGY_HOLD_MS);
        will_wcp_advance(r,1);will_wcp_flush(r);assert(!b.count);
        will_wcp_advance(r,PIGGY_HOLD_MS);will_wcp_flush(r);
    }
    assert(b.count==(full?2u:1u));
    will_wcp_header_t h;size_t hd;
    assert(will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hd)&&h.type==WILL_WCP_ACK&&!(h.flags&WILL_WCP_PIGGYBACK));
    if(full)assert(b.frames[1].n==1470);
    deliver_frame(&b,0,s);assert(a.completed==1&&!r->stats.piggyback_tx);
    if(!legacy)assert(r->stats.piggyback_fallback==1);
    free(s);free(r);
}
static void piggy_window_priority(void){
    link_t a={0}, b={0};will_wcp_t *s=endpoint(&a,2), *r=endpoint(&b,1);
    piggy_on(r,s);
    static uint8_t data[4096];const will_wcp_options_t large={WILL_WCP_P2,true,3};
    assert(will_wcp_send(s,1,WILL_WCP_ECHO,data,sizeof data,&large,NULL,NULL,NULL)==WILL_WCP_OK);
    a.max_frames=1;will_wcp_flush(s);assert(a.count==1);
    will_wcp_header_t h;size_t hd;
    assert(will_wcp_inspect(a.frames[0].bytes,a.frames[0].n,&h,&hd));
    uint8_t window[9]={WILL_WCP_P2,1};
    assert(net_control(r,2,WILL_WCP_WINDOW,1,h.sequence,window,9));
    assert(will_wcp_register(s,WILL_WCP_ECHO,accept_echo,&a));
    enqueue_echo(r,4,WILL_WCP_P1,&b);
    will_wcp_flush(r);assert(b.count==1&&packed_frame(&b,0,WILL_WCP_ECHO,15));
    deliver_frame(&b,0,s);assert(s->tx[0].acknowledged==1&&r->stats.piggyback_window_items==1);
    /* Zero-window, NACK and P0 remain on the ordinary scheduling path. */
    b.count=0;memset(window+1,0,8);
    assert(net_control(r,2,WILL_WCP_WINDOW,1,h.sequence,window,9));
    enqueue_echo(r,5,WILL_WCP_P0,&b);will_wcp_flush(r);
    assert(b.count>=2&&will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hd)&&h.type==WILL_WCP_WINDOW);
    free(s);free(r);
}
static void piggy_negotiate(bool both){
    link_t a={0},b={0};will_wcp_t *x=endpoint(&a,1),*y=endpoint(&b,2);
    x->config.piggyback=true;y->config.piggyback=both;
    x->peers[2].status.online=y->peers[1].status.online=false;
    net_probe(x,0,1000);net_probe(y,0,1000);will_wcp_flush(x);will_wcp_flush(y);
    /* Old receiver understands the original 2-byte frame-limit response;
     * simulated disabled peer never echoes the new high capability bit. */
    deliver_frame(&a,0,y);deliver_frame(&b,0,x);
    will_wcp_flush(x);will_wcp_flush(y);
    deliver_frame(&a,1,y);deliver_frame(&b,1,x);
    assert(x->peers[2].status.online&&y->peers[1].status.online);
    assert(x->peers[2].status.frame_limit==1470&&y->peers[1].status.frame_limit==1470);
    assert(x->peers[2].status.piggyback==both&&y->peers[1].status.piggyback==both);
    assert(will_wcp_peer_p2p_ack(x,2)&&will_wcp_peer_p2p_ack(y,1));
    net_lose_peer(x,&x->peers[2]);assert(!x->peers[2].status.piggyback);
    free(x);free(y);
}
static void piggy_malformed(void){
    link_t a={0},b={0};will_wcp_t*s=endpoint(&a,2),*r=endpoint(&b,1);piggy_on(r,s);
    piggy_response(s,&a,r,&b);
    assert(will_wcp_register(s,WILL_WCP_ECHO,accept_echo,&a));
    /* Whole HMAC is valid, but second ACK tuple has invalid lane. No partial
     * feedback or handler may run. Also reject a corrupt authentication tag. */
    will_wcp_header_t h={.type=WILL_WCP_ECHO,.flags=WILL_WCP_AUTH|WILL_WCP_RELIABLE|WILL_WCP_PIGGYBACK|WILL_WCP_P1,
        .src=1,.dst=2,.epoch=1,.target_epoch=1,.sequence=1,.transaction=2,.count=1,.length=12};
    uint8_t frame[WILL_WCP_HEADER+12+32],tag[32],mac[6]={0};mac[5]=1;
    assert(will_wcp_encode_compact_header(frame,sizeof frame,&h));
    uint8_t *p=frame+WILL_WCP_HEADER;p[0]=0;
    p[1]=WILL_WCP_P2;will_wcp_write_le(p+2,s->tx[0].sequence,4);
    p[6]=3;will_wcp_write_le(p+7,1,4);p[11]=2;
    assert(sign_frame(NULL,s->peers[1].key,32,frame,WILL_WCP_HEADER+12,tag));
    memcpy(frame+WILL_WCP_HEADER+12,tag,16);
    size_t len=will_wcp_compact(frame,WILL_WCP_HEADER+12+16,&h);
    will_wcp_receive(s,mac,frame,len);
    assert(s->stats.invalid==1&&!a.completed&&!a.received);
    frame[len-1]^=1;will_wcp_receive(s,mac,frame,len);
    assert(s->stats.auth_failed==1&&!a.completed&&!a.received);
    free(s);free(r);
}
static void piggy_multi_peer(void){
    link_t a={0},b={0};will_wcp_t*r=endpoint(&b,1),*s=endpoint(&a,2);piggy_on(r,s);
    r->peers[3].config.id=3;r->peers[3].config.mac[5]=3;
    r->peers[3].status=(will_wcp_node_status_t){.online=true,.compact=true,.piggyback=true,.frame_limit=1470,.epoch=1};
    const uint8_t lane=WILL_WCP_P2;
    assert(net_control_hold(r,2,WILL_WCP_ACK,1,9,&lane,1,2));
    assert(net_control(r,3,WILL_WCP_CANCEL,1,6,&lane,1));
    enqueue_echo(r,4,WILL_WCP_P1,&b);
    will_wcp_flush(r);assert(b.count==3&&!r->stats.piggyback_tx);
    will_wcp_header_t h;size_t hd;
    assert(will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hd)&&h.type==WILL_WCP_ACK);
    assert(will_wcp_inspect(b.frames[1].bytes,b.frames[1].n,&h,&hd)&&h.type==WILL_WCP_CANCEL&&h.dst==3);
    free(r);free(s);
}
typedef struct { bool redirect, wrong_key, suppress; uint32_t ticket; } p2p_reply_t;
static bool p2p_response(will_wcp_t *w,const will_wcp_message_t *msg,void *ctx) {
    p2p_reply_t *r=ctx;
    uint8_t body[4132]={0};
    assert(msg->length==32 && msg->type==WILL_WCP_P2P_ACQUIRE);
    memcpy(body,msg->data,32);
    if(r->wrong_key) body[12]^=1;
    will_wcp_options_t opt={r->redirect?WILL_WCP_P0:WILL_WCP_P1,true,msg->transaction};
    if(will_wcp_send(w,msg->peer,r->redirect?WILL_WCP_P2P_REDIRECT:WILL_WCP_P2P_TRANSFER,
        body,r->redirect?37:sizeof(body),&opt,NULL,NULL,&r->ticket)==WILL_WCP_OK &&
        r->suppress && will_wcp_peer_p2p_ack(w,msg->peer)) will_wcp_response_queued(w);
    return true;
}
static void p2p_ack_case(bool negotiated,bool redirect,bool wrong_key,bool force_ack,bool busy) {
    link_t a={0},b={0};
    will_wcp_t *requester=endpoint(&a,1),*source=endpoint(&b,2);
    requester->peers[2].p2p_ack=source->peers[1].p2p_ack=negotiated;
    p2p_reply_t reply={.redirect=redirect,.wrong_key=wrong_key,.suppress=!force_ack};
    assert(will_wcp_register(source,WILL_WCP_P2P_ACQUIRE,p2p_response,&reply));
    assert(will_wcp_register(requester,WILL_WCP_P2P_TRANSFER,accept_echo,&a));
    assert(will_wcp_register(requester,WILL_WCP_P2P_REDIRECT,accept_echo,&a));
    if(busy) for(unsigned i=1;i<=8;++i) {
        uint8_t data=0; will_wcp_options_t opt={WILL_WCP_P1,true,100+i};
        assert(will_wcp_send(source,1,WILL_WCP_ECHO,&data,1,&opt,NULL,NULL,NULL)==WILL_WCP_OK);
    }
    uint8_t key[32]={1,2,1};
    will_wcp_options_t options={WILL_WCP_P0,true,42}; uint32_t ticket;
    assert(will_wcp_send(requester,2,WILL_WCP_P2P_ACQUIRE,key,sizeof(key),&options,
                         complete_ack,&a,&ticket)==WILL_WCP_OK);
    assert(will_wcp_ticket_pending(requester,ticket));
    will_wcp_flush(requester); assert(a.count==1);
    deliver_frame(&a,0,source); will_wcp_flush(source);
    unsigned acks=0,first=32; will_wcp_header_t h;size_t hd;
    for(unsigned i=0;i<b.count;++i) {
        assert(will_wcp_inspect(b.frames[i].bytes,b.frames[i].n,&h,&hd));
        if(h.type==WILL_WCP_ACK) ++acks;
        if((h.type==WILL_WCP_P2P_TRANSFER||h.type==WILL_WCP_P2P_REDIRECT)&&!h.fragment) first=i;
    }
    assert(acks==(!negotiated||force_ack||busy));
    assert(source->stats.p2p_implicit_ack_tx==(unsigned)(negotiated&&!force_ack&&!busy));
    assert(!requester->stats.p2p_implicit_ack_tx&&!source->stats.p2p_implicit_ack_rx);
    assert((first==32)==busy);
    if(!busy) {
        deliver_frame(&b,first,requester);
        bool implicit=negotiated&&!wrong_key;
        assert(a.completed==implicit);
        assert(will_wcp_ticket_pending(requester,ticket)==!implicit);
        assert(requester->stats.p2p_implicit_ack_rx==(unsigned)implicit);
        deliver_frame(&b,first,requester); /* identical reply replay */
        assert(requester->stats.p2p_implicit_ack_rx==(unsigned)implicit);
        if(!redirect) assert(!a.received); /* only WCP delivery, no business result on first fragment */
    }
    deliver_frame(&a,0,source); /* identical ACQUIRE replay uses ordinary ACK */
    assert(source->stats.p2p_implicit_ack_tx==(unsigned)(negotiated&&!force_ack&&!busy));
    if(will_wcp_ticket_pending(requester,ticket)) {
        for(unsigned i=0;i<TX_SLOTS;++i) if(requester->tx[i].ticket==ticket)
            requester->tx[i].done=NULL;
        assert(will_wcp_cancel(requester,ticket));
    }
    free(requester);free(source);
}
typedef struct { unsigned ok, cancelled; } taken_completion_t;
static void taken_completion(will_wcp_status_t status, void *ctx) {
    taken_completion_t *c=ctx;
    if(status==WILL_WCP_OK) ++c->ok;
    else if(status==WILL_WCP_CANCELLED) ++c->cancelled;
    else assert(false);
}
static void p2p_taken_ticket(void) {
    link_t a={0}; will_wcp_t *source=endpoint(&a,2);
    source->config.p2p_taken_ack=true;
    source->peers[1].p2p_ack=source->peers[1].p2p_taken_ack=true;
    uint8_t body[WILL_WCP_P2P_TRANSFER_BYTES]={1,2,1};
    const will_wcp_options_t opt={WILL_WCP_P1,true,42};
    uint32_t ticket=0; taken_completion_t c={0};
    assert(will_wcp_send(source,1,WILL_WCP_P2P_TRANSFER,body,sizeof(body),
         &opt,taken_completion,&c,&ticket)==WILL_WCP_OK);
    will_wcp_message_t receipt={.peer=1,.type=WILL_WCP_P2P_TAKEN,
        .transaction=42,.data=body,.length=WILL_WCP_P2P_KEY_BYTES};
    will_wcp_message_t wrong=receipt; wrong.transaction++;
    assert(!will_wcp_retire_taken(source,ticket,&wrong));
    wrong=receipt; wrong.peer=2; assert(!will_wcp_retire_taken(source,ticket,&wrong));
    wrong=receipt; wrong.length--; assert(!will_wcp_retire_taken(source,ticket,&wrong));
    wrong=receipt; wrong.type=WILL_WCP_P2P_TAKEN_QUERY;
    assert(!will_wcp_retire_taken(source,ticket,&wrong));
    uint8_t bad[WILL_WCP_P2P_KEY_BYTES]; memcpy(bad,body,sizeof bad); bad[16]^=1;
    wrong=receipt; wrong.data=bad;
    assert(!will_wcp_retire_taken(source,ticket,&wrong));
    assert(!will_wcp_retire_taken(source,ticket+1,&receipt));
    /* Wrong type live ticket, identical transaction and body, stays pending. */
    uint32_t other=0;
    assert(will_wcp_send(source,1,WILL_WCP_ECHO,body,sizeof body,&opt,
        taken_completion,&c,&other)==WILL_WCP_OK);
    assert(!will_wcp_retire_taken(source,other,&receipt));
    assert(will_wcp_ticket_pending(source,other));
    assert(will_wcp_cancel(source,other)); assert(c.cancelled==1);
    /* Valid older receipt can cancel a matching queued or partially sent
     * repeat, never signal transport OK or increment terminal ACK count. */
    assert(will_wcp_retire_taken(source,ticket,&receipt));
    assert(c.cancelled==2 && c.ok==0 && !source->stats.p2p_taken_ack_rx);
    assert(!will_wcp_ticket_pending(source,ticket));
    assert(will_wcp_send(source,1,WILL_WCP_P2P_TRANSFER,body,sizeof(body),
        &opt,taken_completion,&c,&ticket)==WILL_WCP_OK);
    a.max_frames=1; will_wcp_flush(source); assert(a.count==1);
    assert(will_wcp_retire_taken(source,ticket,&receipt));
    assert(c.cancelled==3 && c.ok==0 && !source->stats.p2p_taken_ack_rx);
    assert(!will_wcp_ticket_pending(source,ticket));
    /* A query is distinct from a data delivery acknowledgement. */
    const will_wcp_options_t query_opt={WILL_WCP_P0,true,42};
    assert(will_wcp_send(source,1,WILL_WCP_P2P_TAKEN_QUERY,body,receipt.length,
        &query_opt,taken_completion,&c,&ticket)==WILL_WCP_OK);
    a.max_frames=0; will_wcp_flush(source);
    assert(will_wcp_retire_taken(source,ticket,&receipt));
    assert(c.ok==1 && !source->stats.p2p_taken_ack_rx);
    /* A fully sent matching transfer retires exactly once and counts only
     * when feature was negotiated (legacy business receipts still work). */
    assert(will_wcp_send(source,1,WILL_WCP_P2P_TRANSFER,body,sizeof(body),
        &opt,taken_completion,&c,&ticket)==WILL_WCP_OK);
    will_wcp_flush(source);
    assert(will_wcp_retire_taken(source,ticket,&receipt));
    assert(c.ok==2 && source->stats.p2p_taken_ack_rx==1);
    assert(!will_wcp_retire_taken(source,ticket,&receipt));
    source->peers[1].p2p_taken_ack=false;
    assert(will_wcp_send(source,1,WILL_WCP_P2P_TRANSFER,body,sizeof(body),
        &opt,taken_completion,&c,&ticket)==WILL_WCP_OK);
    will_wcp_flush(source);
    assert(will_wcp_retire_taken(source,ticket,&receipt));
    assert(c.ok==3 && source->stats.p2p_taken_ack_rx==1);
    free(source);
}
static void p2p_capability_legacy(void) {
    link_t a={0},b={0};
    will_wcp_t *old=endpoint(&a,1),*modern=endpoint(&b,2);
    old->peers[2].status.online=modern->peers[1].status.online=false;
    /* Exact old offer, lacking the new bit. A modern responder must not
     * echo the bit to an old peer that rejects frame limits above 1470. */
    assert(net_control(old,2,WILL_WCP_JOIN,0,0x57430000u|1470,NULL,0));
    old->peers[2].challenge=old->control_sequence;
    will_wcp_flush(old); deliver_frame(&a,0,modern); will_wcp_flush(modern);
    will_wcp_header_t h;size_t hd;
    assert(will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hd));
    assert(h.type==WILL_WCP_JOIN_REPLY && h.length==2);
    assert(will_wcp_read_le(b.frames[0].bytes+hd,2)==1470);
    deliver_frame(&b,0,old); assert(!will_wcp_peer_p2p_ack(old,2));
    /* Simulate an old responder to the modern offer: its reply has only
     * frame_limit. A modern client must keep explicit ACK behavior. */
    b.count=a.count=0;
    net_probe(modern,0,1000);will_wcp_flush(modern);
    assert(will_wcp_inspect(b.frames[0].bytes,b.frames[0].n,&h,&hd));
    assert(h.type==WILL_WCP_JOIN && (h.transaction&P2P_ACK_CAP));
    uint8_t limit[2];will_wcp_write_le(limit,1470,2);
    assert(net_control(old,2,WILL_WCP_JOIN_REPLY,1,h.sequence,limit,2));
    will_wcp_flush(old);deliver_frame(&a,0,modern);
    assert(modern->peers[1].status.online&&!will_wcp_peer_p2p_ack(modern,1));
    free(old);free(modern);
}
void test_piggyback(void) {
    piggy_negotiate(true);piggy_negotiate(false);
    p2p_capability_legacy();p2p_taken_ticket();
    p2p_ack_case(true,false,false,false,false);
    p2p_ack_case(true,true,false,false,false);
    p2p_ack_case(false,false,false,false,false);
    p2p_ack_case(true,false,true,false,false);
    p2p_ack_case(true,true,true,false,false);
    p2p_ack_case(true,false,false,true,false);
    p2p_ack_case(true,false,false,false,true);
    piggy_delayed_clock(false);piggy_delayed_clock(true);
    piggy_exchange(false);piggy_exchange(true);
    piggy_fallback(false,false);piggy_fallback(true,false);piggy_fallback(false,true);
    piggy_window_priority();piggy_malformed();piggy_multi_peer();
    puts("piggyback: negotiated/legacy, footer-before-carrier, carrier loss+replay, deadline/full frame, zero window, invalid auth/format, multi-peer P0/CANCEL verified");
}
