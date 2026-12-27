#include "../../firmware/components/will_net/src/net_internal.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <stdio.h>

typedef struct {
    struct { size_t n; uint8_t bytes[WILL_WCP_MAX_FRAME]; } frames[32];
    unsigned count, completed, rejected, received, max_frames;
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
    w->config = (will_wcp_config_t){.local_id = id, .epoch = 1, .secure = true,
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
