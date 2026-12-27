#include "../../firmware/components/will_net/src/net_internal.h"
#include <assert.h>

typedef struct {
    unsigned pending, phy;
    unsigned ack, app_p0, bulk;
} radio_t;

/* ESP-NOW models both shared credits and the global drain before changing the
 * peer's PHY. Each call to complete_one simulates exactly one MAC completion. */
static will_wcp_status_t radio_send(void *ctx, const uint8_t mac[6],
                                   const uint8_t *data, size_t length) {
    (void)mac;
    radio_t *r = ctx;
    will_wcp_header_t header;
    size_t header_size;
    assert(will_wcp_inspect(data, length, &header, &header_size));
    bool control = (header.flags & 3) == WILL_WCP_P0;
    unsigned phy = control ? 6 : 24, window = control ? 2 : 4;
    if (r->pending >= window || (r->pending && r->phy != phy))
        return WILL_WCP_BUSY;
    r->phy = phy;
    ++r->pending;
    if (!control)
        ++r->bulk;
    else if (header.type == WILL_WCP_ACK)
        ++r->ack;
    else
        ++r->app_p0;
    return WILL_WCP_OK;
}

static bool radio_can_send(void *ctx) {
    return ((radio_t *)ctx)->pending < 4;
}

static void complete_one(will_wcp_t *w, radio_t *r) {
    assert(r->pending);
    --r->pending;
    will_wcp_flush(w);
}

static void enqueue(will_wcp_t *w, will_wcp_priority_t priority) {
    const will_wcp_options_t options = {.priority = priority};
    assert(will_wcp_send(w, 2, WILL_WCP_ECHO, NULL, 0, &options,
                         NULL, NULL, NULL) == WILL_WCP_OK);
}

static void enqueue_ack(will_wcp_t *w) {
    uint8_t lane = WILL_WCP_P2;
    assert(net_control(w, 2, WILL_WCP_ACK, 1, 1, &lane, sizeof(lane)));
}

static will_wcp_t *start_radio(radio_t *r) {
    const will_wcp_config_t config = {
        .local_id = 1, .epoch = 1, .transport = {.send = radio_send,
                                                .can_send = radio_can_send,
                                                .ctx = r},
        .peer_count = 1, .peers = {{.id = 2}},
    };
    /* No real driver or discovery: configure a discovered link, then use the
     * production queuing, frame encoding and flush paths unchanged. */
    will_wcp_t *w = calloc(1, sizeof(*w));
    assert(w);
    w->config = config;
    w->frame_limit = 250;
    w->running = true;
    w->peers[2].config = config.peers[0];
    w->peers[2].status = (will_wcp_node_status_t){.online = true, .epoch = 1,
                                                .frame_limit = 250};
    for (unsigned i = 0; i < 8; ++i)
        enqueue(w, WILL_WCP_P2);
    will_wcp_flush(w);
    assert(r->pending == 4 && r->bulk == 4);
    return w;
}

void test_radio_drain(void) {
    radio_t r = {0};
    will_wcp_t *w = start_radio(&r);
    enqueue_ack(w);
    for (unsigned i = 0; i < 4; ++i)
        complete_one(w, &r);
    assert(r.ack == 1 && r.bulk == 4);
    free(w);

    r = (radio_t){0};
    w = start_radio(&r);
    enqueue(w, WILL_WCP_P0);
    for (unsigned i = 0; i < 4; ++i)
        complete_one(w, &r);
    assert(r.app_p0 == 1 && r.bulk == 4);
    free(w);

    r = (radio_t){0};
    w = start_radio(&r);
    for (unsigned i = 0; i < 10; ++i)
        enqueue_ack(w);
    for (unsigned i = 0; i < 9; ++i)
        complete_one(w, &r);
    assert(r.ack >= 4 && r.bulk > 4 && w->control_count);
    free(w);
}
