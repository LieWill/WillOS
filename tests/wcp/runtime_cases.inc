typedef struct {
    unsigned calls;
    will_wcp_rpc_result_t result;
    uint8_t status;
    uint32_t value;
} runtime_apply_report_t;

static void runtime_apply_report(will_wcp_rpc_result_t result,
                                 const uint8_t *data, size_t size, void *ctx) {
    runtime_apply_report_t *report = ctx;
    report->calls++;
    report->result = result;
    if (result == WILL_WCP_RPC_OK) {
        assert(size == WILL_RPC_APPLY_REPLY_SIZE);
        report->status = data[0];
        report->value = will_wcp_read_le(data + 1, 4);
    } else {
        assert(!size);
    }
}

static runtime_apply_report_t runtime_apply_call(will_runtime_t *source,
    const will_apply_request_t *request, bool query) {
    runtime_apply_report_t report = {0};
    assert(will_runtime_apply(source, request, query, 180,
                              runtime_apply_report, &report) == WILL_WCP_OK);
    assert(will_runtime_deadline_ms(source) <= clock_ms(&nodes[1]) + 180);
    advance(200);
    assert(report.calls == 1);
    return report;
}

static void test_runtime_replay_ready(void) {
    const will_apply_entry_t method = {1, 1, apply_increment};
    will_runtime_config_t config = {
        .master = 1, .roster = 3, .page_size = 4096,
        .methods = &method, .method_count = 1,
    };
    size = 2;
    for (unsigned i = 1; i <= size; ++i) {
        config.network = node_config(i, 1, false);
        nodes[i].runtime = will_runtime_open(&config);
        assert(nodes[i].runtime);
        nodes[i].wcp = will_runtime_transport(nodes[i].runtime);
        assert(!will_runtime_deadline_ms(nodes[i].runtime));
    }
    advance(500);
    will_runtime_t *source = nodes[1].runtime;
    will_wdsm_memory_t *owner = will_runtime_memory(nodes[2].runtime);
    for (unsigned i = 1; i <= size; ++i) {
        assert(will_runtime_state(nodes[i].runtime) == WILL_RUNTIME_ACTIVE);
        assert(will_runtime_deadline_ms(nodes[i].runtime) > clock_ms(&nodes[i]));
    }
    address_result_t allocated = {0};
    will_mem_ref_t ref;
    assert(will_mem_alloc(owner, 4096, &ref, 1000, node_two_done, &allocated) ==
           WILL_OK);
    advance(300);
    assert(allocated.calls == 1 && allocated.status == WILL_OK);

    will_apply_request_t request = {ref, 2, 1, 1, 1, 0, 4096, 1, 1, 1};
    runtime_apply_report_t report = runtime_apply_call(source, &request, true);
    assert(report.result == WILL_WCP_RPC_MISSING);
    drop_forever = WILL_WCP_APPLY_RESULT;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_TIMEOUT);
    drop_forever = 0;
    advance(600);

    for (unsigned query = 0; query <= 1; ++query) {
        report = runtime_apply_call(source, &request, query);
        assert(report.result == WILL_WCP_RPC_OK && !report.status &&
               report.value == 1);
    }
    will_apply_request_t conflicting = request;
    conflicting.argument = 0;
    report = runtime_apply_call(source, &conflicting, false);
    assert(report.result == WILL_WCP_RPC_DENIED);
    request.request++;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_OK && !report.status && report.value == 2);
    request.request--;
    report = runtime_apply_call(source, &request, false);
    assert(report.result == WILL_WCP_RPC_MISSING);

    uint8_t byte = 0;
    assert(will_mem_read(owner, ref, 4095, &byte, 1) == WILL_OK && byte == 2);
    for (unsigned i = 1; i <= size; ++i) {
        assert(will_runtime_close(nodes[i].runtime) == WILL_OK);
        nodes[i].runtime = NULL;
        nodes[i].wcp = NULL;
    }
}
