typedef struct {
    char key[16];
    size_t size;
    uint8_t data[WILL_TXN_STORE_SIZE + 64];
} txn_test_record_t;

typedef struct {
    txn_test_record_t records[19], staged;
    uint64_t time;
    unsigned commits, closes;
    bool fail_commit, commit_before_failure;
} txn_test_store_t;

static txn_test_record_t *txn_test_record(txn_test_store_t *store,
                                          const char *key, bool create) {
    txn_test_record_t *empty = NULL;
    for (size_t i = 0; i < sizeof(store->records) / sizeof(store->records[0]); ++i) {
        txn_test_record_t *record = &store->records[i];
        if (!strcmp(record->key, key))
            return record;
        if (!empty && !record->key[0])
            empty = record;
    }
    assert(!create || empty);
    return create ? empty : NULL;
}

static will_txn_store_result_t txn_test_read(void *ctx, const char *key,
                                            uint8_t *data, size_t *length) {
    txn_test_record_t *record = txn_test_record(ctx, key, false);
    if (!record)
        return WILL_TXN_STORE_MISSING;
    if (record->size > *length)
        return WILL_TXN_STORE_ERROR;
    *length = record->size;
    memcpy(data, record->data, *length);
    return WILL_TXN_STORE_OK;
}

static bool txn_test_write(void *ctx, const char *key, const uint8_t *data,
                           size_t length) {
    txn_test_store_t *store = ctx;
    assert(strlen(key) < sizeof(store->staged.key));
    assert(length <= sizeof(store->staged.data));
    strcpy(store->staged.key, key);
    store->staged.size = length;
    memcpy(store->staged.data, data, length);
    return true;
}

static bool txn_test_commit(void *ctx) {
    txn_test_store_t *store = ctx;
    store->time += 47;
    if (!store->fail_commit || store->commit_before_failure) {
        *txn_test_record(store, store->staged.key, true) = store->staged;
        ++store->commits;
    }
    return !store->fail_commit;
}

static void txn_test_close(void *ctx) {
    txn_test_store_t *store = ctx;
    memset(&store->staged, 0, sizeof(store->staged));
    ++store->closes;
}

static uint64_t txn_test_time(void *ctx) {
    txn_test_store_t *store = ctx;
    return store->time;
}

static will_txn_t *txn_test_create(uint8_t id, uint64_t epoch,
                                   txn_test_store_t *backend) {
    will_txn_destroy(nodes[id].txn);
    will_wcp_destroy(nodes[id].wcp);
    start_node(id, epoch, false);
    const will_txn_config_t config = {.master = master, .roster = (1u << size) - 1};
    const will_txn_store_ops_t ops = {.ctx = backend,
                                     .read = txn_test_read,
                                     .write = txn_test_write,
                                     .commit = txn_test_commit,
                                     .close = txn_test_close,
                                     .now_us = txn_test_time};
    nodes[id].txn = backend ? will_txn_create_with_store(nodes[id].wcp, &config, &ops)
                            : will_txn_create(nodes[id].wcp, &config);
    assert(nodes[id].txn);
    return nodes[id].txn;
}

static bool txn_test_bind(will_txn_t *txn, uint8_t id) {
    return will_txn_bind_layout(txn, nodes[id].wcp, 0x10000000, 4096);
}

static void txn_test_change(will_txn_t *leader, uint32_t expected) {
    uint8_t owner = (expected & 1) ? 0 : 1;
    assert(will_txn_begin(leader, 3, owner, expected, 100) == WILL_WCP_OK);
    advance(100);
}

/* Same logical base/page geometry must not make two backend identities
 * interchangeable. Exercise real member layout admission and the durable
 * loader; rejection must not touch either saved directory. */
static void test_txn_transparent_layout(void) {
    static txn_test_store_t old_store,new_store;
    size=master=2;wide=true;
    txn_test_store_t *stores[]={&old_store,&new_store};
    const uint64_t base=UINT64_C(0x42100000);
    for(unsigned i=0;i<2;++i){
        txn_test_record_t *r=txn_test_record(stores[i],"directory",true);
        strcpy(r->key,"directory");
        r->size=WILL_MEMBER_LAYOUT_BYTES+WILL_TXN_STORE_SIZE;
        r->data[1]=(uint8_t)(6+i);
        will_wcp_write_le(r->data+2,WILL_TXN_RESOURCES,2);
        will_wcp_write_le(r->data+4,base,8);
        will_wcp_write_le(r->data+12,4096,4);
        will_txn_t *t=txn_test_create(master,1+i,stores[i]);
        assert(i?will_txn_enable_transparent_peer_pages(t):will_txn_enable_peer_pages(t));
        assert(will_txn_peer_pages(t) && will_txn_transparent_peer_pages(t)==(i!=0));
        assert(will_txn_bind_layout(t,nodes[master].wcp,base,4096));
        assert(!will_txn_enable_transparent_peer_pages(t));
        assert(!stores[i]->commits);
    }
    for(unsigned i=0;i<2;++i){
        txn_test_record_t before=*txn_test_record(stores[i],"directory",false);
        will_txn_t *t=txn_test_create(master,3+i,stores[i]);
        assert(i?will_txn_enable_peer_pages(t):will_txn_enable_transparent_peer_pages(t));
        assert(!will_txn_bind_layout(t,nodes[master].wcp,base,4096));
        assert(will_txn_storage_failed(t)&&!will_txn_ready(t));
        assert(!stores[i]->commits);
        assert(!memcmp(&before,txn_test_record(stores[i],"directory",false),sizeof before));
    }
    will_txn_t *old=txn_test_create(1,5,NULL),*fresh=txn_test_create(master,5,NULL);
    assert(will_txn_enable_peer_pages(old) && will_txn_enable_transparent_peer_pages(fresh));
    assert(will_txn_bind_layout(old,nodes[1].wcp,base,4096));
    assert(will_txn_bind_layout(fresh,nodes[master].wcp,base,4096));
    advance(1200);
    assert(!will_txn_ready(old)&&!will_txn_ready(fresh));
    old=txn_test_create(1,6,NULL);
    assert(will_txn_enable_transparent_peer_pages(old));
    assert(will_txn_bind_layout(old,nodes[1].wcp,base,4096));
    advance(2000);
    assert(will_txn_ready(old)&&will_txn_ready(fresh));
}
static void test_txn_store(void) {
    static txn_test_store_t store;
    size = master = 2;
    txn_test_record_t *legacy = txn_test_record(&store, "directory", true);
    strcpy(legacy->key, "directory");
    legacy->size = WILL_MEMBER_LAYOUT_BYTES + WILL_TXN_STORE_SIZE;
    legacy->data[1] = 2;
    will_wcp_write_le(legacy->data + 2, WILL_TXN_RESOURCES, 2);
    will_wcp_write_le(legacy->data + 4, 0x10000000, 8);
    will_wcp_write_le(legacy->data + 12, 4096, 4);
    legacy->data[WILL_MEMBER_LAYOUT_BYTES + 3 * 13] = 1;
    legacy->data[WILL_MEMBER_LAYOUT_BYTES + 3 * 13 + 1] = 1;
    assert(txn_test_bind(txn_test_create(1, 1, NULL), 1));
    will_txn_t *leader = txn_test_create(master, 1, &store);
    assert(txn_test_bind(leader, master));
    advance(750);
    check_cluster(1, 1);
    for (uint32_t generation = 1; generation <= 20; ++generation) {
        txn_test_change(leader, generation);
        assert(will_txn_state(leader) == WILL_TXN_COMMITTED);
    }
    check_cluster(1, 21);
    assert(will_txn_saves(leader) == 20 && will_txn_commit_us(leader) == 47);
    assert(store.commits == 22 && !store.closes);
    txn_test_record_t *wal = txn_test_record(&store, "wal_02", false);
    txn_test_record_t *snap_a = txn_test_record(&store, "snap_a", false);
    txn_test_record_t *snap_b = txn_test_record(&store, "snap_b", false);
    assert(wal && snap_a && snap_b && wal->size < snap_a->size);
    snap_a->data[snap_a->size - 1] ^= 1;
    leader = txn_test_create(master, 2, &store);
    assert(store.closes == 1 && txn_test_bind(leader, master));
    advance(850);
    check_cluster(1, 21);
    memset(wal, 0, sizeof(*wal));
    leader = txn_test_create(master, 3, &store);
    assert(!txn_test_bind(leader, master));
    assert(will_txn_storage_failed(leader) && !will_txn_ready(leader));
}

static void test_txn_store_bootstrap(void) {
    static txn_test_store_t store, damaged;
    size = master = 2;
    assert(txn_test_bind(txn_test_create(1, 1, NULL), 1));
    will_txn_t *leader = txn_test_create(master, 1, &store);
    assert(txn_test_bind(leader, master));
    advance(750);
    for (uint32_t generation = 0; generation < 9; ++generation) {
        txn_test_change(leader, generation);
        assert(will_txn_state(leader) == WILL_TXN_COMMITTED);
    }
    txn_test_record_t *first = txn_test_record(&store, "snap_b", false);
    assert(first && !txn_test_record(&store, "snap_a", false));
    first->data[first->size - 1] ^= 1;
    leader = txn_test_create(master, 2, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    check_cluster(1, 9);

    /* A hole must fail even when later WAL entries survive. */
    damaged = store;
    txn_test_record_t *wal = txn_test_record(&damaged, "wal_03", false);
    assert(wal);
    memset(wal, 0, sizeof(*wal));
    leader = txn_test_create(master, 3, &damaged);
    assert(!txn_test_bind(leader, master) && will_txn_storage_failed(leader));

    /* A contiguous but too-short prefix cannot explain snapshot B. */
    damaged = store;
    wal = txn_test_record(&damaged, "wal_07", false);
    assert(wal);
    memset(wal, 0, sizeof(*wal));
    wal = txn_test_record(&damaged, "wal_08", false);
    assert(wal);
    memset(wal, 0, sizeof(*wal));
    leader = txn_test_create(master, 4, &damaged);
    assert(!txn_test_bind(leader, master) && will_txn_storage_failed(leader));

    leader = txn_test_create(master, 5, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    for (uint32_t generation = 9; generation < 17; ++generation) {
        txn_test_change(leader, generation);
        assert(will_txn_state(leader) == WILL_TXN_COMMITTED);
    }
    txn_test_record_t *second = txn_test_record(&store, "snap_a", false);
    assert(second);
    memset(second, 0, sizeof(*second));
    leader = txn_test_create(master, 6, &store);
    assert(!txn_test_bind(leader, master) && will_txn_storage_failed(leader));
}

static void test_txn_store_fault(void) {
    static txn_test_store_t store;
    size = master = 2;
    assert(txn_test_bind(txn_test_create(1, 1, NULL), 1));
    will_txn_t *leader = txn_test_create(master, 1, &store);
    assert(txn_test_bind(leader, master));
    advance(750);
    drop_forever = WILL_WCP_COMMIT;
    assert(will_txn_begin(leader, 3, 1, 0, 100) == WILL_WCP_OK);
    advance(30);
    assert(will_txn_state(leader) == WILL_TXN_COMMITTED && !will_txn_ready(leader));
    assert(!will_txn_set_leader(leader, (will_leader_t){2, master}));
    assert(!will_txn_set_policy(leader, WILL_MEMBER_QUORUM));
    drop_forever = 0;
    advance(100);
    check_cluster(1, 1);
    store.fail_commit = true;
    txn_test_change(leader, 1);
    assert(will_txn_storage_failed(leader) && !will_txn_ready(leader));
    assert(will_txn_commit_us(leader) == 47 && store.commits == 1);
    store.fail_commit = false;
    leader = txn_test_create(master, 2, &store);
    assert(txn_test_bind(leader, master));
    advance(1300);
    check_cluster(1, 1);

    store.fail_commit = true;
    store.commit_before_failure = true;
    txn_test_change(leader, 1);
    assert(will_txn_storage_failed(leader) && !will_txn_ready(leader));
    assert(store.commits == 2);
    store.fail_commit = false;
    leader = txn_test_create(master, 3, &store);
    assert(txn_test_bind(leader, master));
    advance(1300);
    check_cluster(0, 2);

    leader = txn_test_create(master, 4, &store);
    assert(!will_txn_bind_layout(leader, nodes[master].wcp, 0x10000000, 2048));
    assert(will_txn_storage_failed(leader) && !will_txn_ready(leader));
}

static void txn_test_group(will_txn_t *txn, uint32_t expected) {
    for (uint8_t page = 0; page < 3; ++page)
        assert(will_txn_begin(txn, page, (expected & 1) ? 0 : 1,
                              expected, 200) == WILL_WCP_OK);
    advance(250);
}

static void txn_test_group_entries(will_txn_t *txn, uint32_t generation) {
    for (uint8_t page = 0; page < 3; ++page) {
        will_resource_t entry;
        assert(will_txn_get(txn, page, &entry));
        assert(entry.generation == generation && entry.owner == (generation & 1));
    }
}

static void test_txn_store_group(void) {
    static txn_test_store_t store, damaged;
    size = master = 2;
    assert(txn_test_bind(txn_test_create(1, 1, NULL), 1));
    will_txn_t *leader = txn_test_create(master, 1, &store);
    assert(txn_test_bind(leader, master));
    advance(750);

    /* Mixed v1, v2 (three pages), v1 WAL, one commit for the group. */
    txn_test_change(leader, 0);
    assert(store.commits == 1);
    txn_test_group(leader, 0);
    printf("txn_store_group: pages=3 backend_commits=%u\n", store.commits - 1);
    assert(store.commits == 2 && will_txn_saves(leader) == 2);
    txn_test_group_entries(leader, 1);
    txn_test_record_t *record = txn_test_record(&store, "wal_01", false);
    assert(record && record->data[0] == 2);
    txn_test_change(leader, 1);
    assert(store.commits == 3 && txn_test_record(&store, "wal_02", false)->data[0] == 1);
    leader = txn_test_create(master, 2, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    check_cluster(0, 2);
    txn_test_group_entries(leader, 1);

    /* Cross the first snapshot boundary with a group: the snapshot must
     * contain none of its tentative updates, or replay cannot succeed. */
    for (uint32_t g = 1; g < 7; ++g)
        txn_test_group(leader, g);
    assert(store.commits == 10);
    leader = txn_test_create(master, 3, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    txn_test_group_entries(leader, 7);

    /* Backend can report failure with either outcome: recover all or none. */
    store.fail_commit = true;
    txn_test_group(leader, 7);
    assert(will_txn_storage_failed(leader));
    store.fail_commit = false;
    leader = txn_test_create(master, 4, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    txn_test_group_entries(leader, 7);
    store.fail_commit = store.commit_before_failure = true;
    txn_test_group(leader, 7);
    assert(will_txn_storage_failed(leader));
    store.fail_commit = false;
    leader = txn_test_create(master, 5, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    txn_test_group_entries(leader, 8);

    /* Damage one entry in the last group, leaving its checksum unchanged. */
    damaged = store;
    record = txn_test_record(&damaged, "wal_09", false);
    assert(record && record->data[0] == 2);
    record->data[record->size - 6] ^= 1;
    leader = txn_test_create(master, 6, &damaged);
    assert(!txn_test_bind(leader, master) && will_txn_storage_failed(leader));

    /* Continue past ring rotation, then replay from the alternate snapshot. */
    leader = txn_test_create(master, 7, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    for (uint32_t g = 8; g < 20; ++g)
        txn_test_group(leader, g);
    record = txn_test_record(&store, "snap_a", false);
    assert(record);
    record->data[record->size - 1] ^= 1;
    leader = txn_test_create(master, 8, &store);
    assert(txn_test_bind(leader, master));
    advance(850);
    txn_test_group_entries(leader, 20);
}
