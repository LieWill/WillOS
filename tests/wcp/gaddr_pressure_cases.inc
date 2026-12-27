typedef struct {
    unsigned calls;
    will_page_id_t page;
    will_status_t status;
} pressure_result_t;

static void pressure_done(will_status_t status, will_page_id_t page, void *ctx) {
    pressure_result_t *r = ctx;
    ++r->calls;
    r->page = page;
    r->status = status;
}

static unsigned pressure_fill(will_wcp_t *net, uint8_t peer,
                              will_wcp_reservation_t *held, unsigned capacity) {
    const will_wcp_options_t options = {WILL_WCP_P0, true, 0};
    unsigned i = 0;
    for (; i < capacity; ++i) {
        uint8_t *data;
        will_wcp_status_t status = will_wcp_tx_reserve(
            net, peer, WILL_WCP_ECHO, 1, &options, 0, held + i, &data);
        if (status == WILL_WCP_BUSY)
            break;
        assert(status == WILL_WCP_OK);
    }
    assert(i > 0 && i < capacity);
    return i;
}

static void test_gaddr_pressure(void) {
    master = 2;
    size = 3;
    for (uint8_t id = 1; id <= size; ++id)
        address_node(id, 1);
    advance(750);
    will_gaddr_space_t *space = nodes[3].addresses;
    will_wcp_t *net = nodes[3].wcp;
    will_wcp_reservation_t held[32];
    unsigned n = pressure_fill(net, master, held, 32);
    pressure_result_t first = {0}, second = {0}, timed = {0};
    will_page_entry_t a, b, c;
    assert(will_gaddr_query(space, 3, &a) == WILL_OK);
    assert(will_gaddr_query(space, 4, &b) == WILL_OK);
    assert(will_gaddr_query(space, 5, &c) == WILL_OK);
    assert(will_gaddr_request(space, 3, true, &a, 700, pressure_done, &first) == WILL_OK);
    assert(will_gaddr_request(space, 4, true, &b, 700, pressure_done, &second) == WILL_OK);
    assert(will_gaddr_request(space, 3, true, &a, 700, pressure_done, &timed) == WILL_ERR_BUSY);
    assert(will_gaddr_request(space, 5, true, &c, 700, pressure_done, &timed) == WILL_ERR_BUSY);
    assert(will_gaddr_local_pending(space, 3) && will_gaddr_local_pending(space, 4));
    assert(will_gaddr_deadline_ms(space) > clock_ms(&nodes[3]));
    advance(40);
    assert(!first.calls && !second.calls);
    for (unsigned i = 0; i < n; ++i)
        will_wcp_tx_release(held[i]);
    advance(650);
    assert(first.calls == 1 && first.status == WILL_OK && first.page == 3);
    assert(second.calls == 1 && second.status == WILL_OK && second.page == 4);
    assert(!will_gaddr_local_pending(space, 3) && !will_gaddr_local_pending(space, 4));

    n = pressure_fill(net, master, held, 32);
    assert(will_gaddr_request(space, 5, true, &c, 30, pressure_done, &timed) == WILL_OK);
    advance(60);
    assert(timed.calls == 1 && timed.status == WILL_ERR_TIMEOUT && timed.page == 5);
    for (unsigned i = 0; i < n; ++i)
        will_wcp_tx_release(held[i]);
    advance(300);
    assert(timed.calls == 1);
    assert(will_gaddr_query(space, 5, &c) == WILL_OK);
    assert(c.state == WILL_PAGE_FREE && c.generation == 0);
}
