/* Exercise the actual compact WCP + RPC paths, including multi-fragment
 * transport replay, loss, and strict matching of business completions. */
static will_wcp_rpc_result_t round_provider(
    void *ctx, will_wcp_type_t op, uint8_t peer, uint64_t object, uint32_t version,
    const uint8_t *input, size_t input_length, uint8_t *out, size_t capacity,
    size_t *length) {
    node_t *node = ctx;
    assert(op == WILL_WCP_TASK_CREATE && peer == 1 && version == 3);
    assert((input_length == 2 || input_length == 4096) &&
           !memcmp(input, sample, input_length));
    assert(object == 4 || object == 4096);
    ++node->provider_calls;
    *length = object;
    assert(capacity >= *length);
    memcpy(out, sample, *length);
    return WILL_WCP_RPC_OK;
}

static void round_request(size_t request, size_t response, unsigned timeout,
                          rpc_result_t *result) {
    assert(will_wcp_rpc_request(nodes[1].rpc, 2, WILL_WCP_TASK_CREATE,
                                response, 3, sample, request, timeout,
                                rpc_done, result) == WILL_WCP_OK);
}

static void test_rpc_rounds(void) {
    wide = true;
    start_network(3);
    will_wcp_providers_t providers = {.task = round_provider, .ctx = &nodes[2]};
    nodes[1].rpc = will_wcp_rpc_create(nodes[1].wcp, NULL);
    nodes[2].rpc = will_wcp_rpc_create(nodes[2].wcp, &providers);
    assert(nodes[1].rpc && nodes[2].rpc);

    /* One request, three data fragments, final response ACK. No extra
     * standalone request ACK is needed on the no-loss path. */
    rpc_result_t result = {0};
    rpc_frames = 0;
    will_wcp_stats_t before, after;
    will_wcp_stats(nodes[1].wcp, &before);
    round_request(2, 4096, 500, &result);
    advance(100);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
           result.length == 4096 && nodes[2].provider_calls == 1);
    assert(rpc_frames == 5);
    will_wcp_stats(nodes[1].wcp, &after);
    assert(after.fragment_acks == before.fragment_acks + 1);

    /* Three request fragments + explicit request ACK + three response
     * fragments + final ACK. A fragmented request keeps its terminal ACK.
     * Reassembly WINDOW traffic is deliberately counted separately. */
    result = (rpc_result_t){0};
    rpc_frames = 0;
    round_request(4096, 4096, 500, &result);
    advance(100);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
           result.length == 4096 && nodes[2].provider_calls == 2);
    assert(rpc_frames == 8);

    /* One lost response fragment and replay of the first request fragment
     * must still complete once. No application result on a partial reply. */
    result = (rpc_result_t){0};
    duplicate_type = WILL_WCP_TASK_CREATE;
    drop_type = WILL_WCP_TASK_RESULT;
    drops = 1;
    drop_src = 2;
    round_request(4096, 4096, 1000, &result);
    advance(500);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
           result.length == 4096 && nodes[2].provider_calls == 3);
    drop_type = duplicate_type = drop_src = 0;

    /* Lose all ordinary ACKs: a valid authenticated response still settles
     * the request; retransmission must not replay the application provider. */
    result = (rpc_result_t){0};
    drop_forever = WILL_WCP_ACK;
    round_request(2, 4, 500, &result);
    advance(500);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
           result.length == 4 && nodes[2].provider_calls == 4);
    result = (rpc_result_t){0};
    round_request(4096, 4, 500, &result);
    advance(500);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_OK &&
           result.length == 4 && nodes[2].provider_calls == 5);
    drop_forever = 0;
    advance(100);

    /* Wrong type from expected peer, or expected type from wrong peer, must
     * not settle business request #6 even with authentic fragmented frames. */
    result = (rpc_result_t){0};
    drop_forever = WILL_WCP_TASK_RESULT;
    drop_src = 2;
    will_wcp_stats(nodes[1].wcp, &before);
    round_request(2, 4096, 180, &result);
    uint8_t response[4097] = {WILL_WCP_RPC_OK};
    memcpy(response + 1, sample, 4096);
    const will_wcp_options_t options = {WILL_WCP_P2, true, 6};
    assert(will_wcp_send(nodes[2].wcp, 1, WILL_WCP_CODE_DATA, response,
                         sizeof(response), &options, NULL, NULL, NULL) == WILL_WCP_OK);
    assert(will_wcp_send(nodes[3].wcp, 1, WILL_WCP_TASK_RESULT, response,
                         sizeof(response), &options, NULL, NULL, NULL) == WILL_WCP_OK);
    advance(100);
    assert(!result.calls);
    will_wcp_stats(nodes[1].wcp, &after);
    assert(after.fragment_acks == before.fragment_acks);
    advance(200);
    assert(result.calls == 1 && result.result == WILL_WCP_RPC_TIMEOUT &&
           nodes[2].provider_calls == 6);
    drop_forever = drop_src = 0;
    advance(1500);
    assert(result.calls == 1);
}
