/* Include after txn_cases.inc. Exercises high page IDs and the full sparse
 * directory snapshot (all 256 generations nonzero), then WAL and reboot. */
static void test_directory256(bool multi) {
    assert(WILL_TXN_RESOURCES == 256);
    static txn_test_store_t store;
    master = 2;
    size = multi ? 8 : 2;
    wide = multi;
    serial_model = multi;
    txn_test_record_t *legacy = txn_test_record(&store, "directory", true);
    strcpy(legacy->key, "directory");
    legacy->size = WILL_MEMBER_LAYOUT_BYTES + WILL_TXN_STORE_SIZE;
    legacy->data[1] = 2;
    will_wcp_write_le(legacy->data + 2, WILL_TXN_RESOURCES, 2);
    will_wcp_write_le(legacy->data + 4, 0x10000000, 8);
    will_wcp_write_le(legacy->data + 12, 4096, 4);
    for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p) {
        uint8_t *entry = legacy->data + WILL_MEMBER_LAYOUT_BYTES + p * 13u;
        entry[0] = p & 1u ? 1 : 0;
        will_wcp_write_le(entry + 1, p & 1u ? 1 : 2, 4);
    }
    for (unsigned n = 1; n <= size; ++n)
        if (n != master) assert(txn_test_bind(txn_test_create(n, 1, NULL), n));
    will_txn_t *leader = txn_test_create(master, 1, &store);
    assert(txn_test_bind(leader, master));
    advance(8000);
    for (unsigned n = 1; n <= size; ++n) {
        assert(will_txn_ready(nodes[n].txn));
        will_resource_t e;
        for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p)
            assert(will_txn_get(nodes[n].txn, p, &e) &&
                   e.owner == (p & 1u) && e.generation == (p & 1u ? 1u : 2u));
        assert(!will_txn_get(nodes[n].txn, 256, &e));
    }
    assert(will_txn_begin(leader, 256, 1, 2, 500) == WILL_WCP_INVALID);
    assert(will_txn_begin(leader, 255, 0, 1, 500) == WILL_WCP_OK);
    assert(will_txn_begin(leader, 127, 0, 1, 500) == WILL_WCP_OK);
    assert(will_txn_begin(leader, 63, 0, 1, 500) == WILL_WCP_OK);
    advance(1000);
    assert(will_txn_ready(leader));
    leader = txn_test_create(master, 2, &store);
    assert(txn_test_bind(leader, master));
    advance(8000);
    for (unsigned n = 1; n <= size; ++n) {
        assert(will_txn_ready(nodes[n].txn));
        will_resource_t e;
        for (unsigned p = 0; p < WILL_TXN_RESOURCES; ++p) {
            bool released = p == 63 || p == 127 || p == 255;
            assert(will_txn_get(nodes[n].txn, p, &e) &&
                   e.owner == (released ? 0u : p & 1u) &&
                   e.generation == (released || !(p & 1u) ? 2u : 1u));
        }
    }
}
