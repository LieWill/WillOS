#include "willos/mm/page_pool.h"

static void pool_done(will_status_t status, will_page_id_t page, void *ctx) {
    address_result_t *r = ctx;
    ++r->calls;
    r->status = status;
    (void)page;
}
static void test_pool256(void) {
    /* Pin and frozen-page bitmap behavior of the actual backing implementation. */
    will_page_pool_t p = {0};
    assert(will_page_pool_open(&p));
    for (unsigned i = 0; i < 256; ++i) {
        uint8_t *data = will_page_pool_reserve(&p, i);
        assert(data && !data[0] && !data[4095]);
        data[0] = data[4095] = (uint8_t)i;
        will_page_pool_publish(&p, i);
    }
    assert(will_page_pool_count(&p.allocated) == 256);
    assert(!will_page_pool_reserve(&p, 255) && !will_page_pool_reserve(&p, 256));
    assert(will_page_pool_access(&p, 255, 256));
    for (unsigned i = 0; i < 8; ++i)
        assert(will_page_pool_access(&p, i*16, 255));
    assert(will_page_pool_test(&p.mapped, 255));
    assert(will_page_pool_count(&p.mapped) == 64);
    will_page_pool_dirty(&p, 255);
    will_page_pool_freeze(&p, 255);
    assert(!will_page_pool_access(&p, 255, 256));
    assert(will_page_pool_test(&p.allocated, 255) && will_page_pool_test(&p.dirty, 255));
    will_page_pool_publish(&p, 255);
    uint8_t *old = will_page_pool_access(&p, 255, 256);
    assert(old && old[4095] == 255);
    will_page_pool_release(&p, 255, old);
    uint8_t *fresh = will_page_pool_reserve(&p, 255);
    assert(fresh == old && !will_page_pool_test(&p.dirty, 255));
    for (unsigned j = 0; j < 4096; ++j) assert(!fresh[j]);
    assert(will_page_pool_access(&p, 254, 256)[4095] == 254);
    will_page_pool_close(&p);

    master = 1;
    size = 2;
    wide = true;
    managed_page = 4096;
    for (unsigned i = 1; i <= size; ++i) managed_node(i, 1);
    advance(1000);
    will_wdsm_memory_t *a = nodes[1].memory, *b = nodes[2].memory;
    will_mem_ref_t refs[256];
    uint8_t source[4096], dest[4096];
    for (unsigned i = 0; i < 256; ++i) {
        address_result_t done = {0};
        assert(will_mem_alloc(a, 4096, &refs[i], 2000, pool_done, &done) == WILL_OK);
        advance(200);
        assert(done.calls == 1 && done.status == WILL_OK);
        assert(refs[i].address == 0x10000000u + i * 4096u);
        for (unsigned j = 0; j < sizeof(source); ++j)
            source[j] = (uint8_t)(i + j);
        assert(will_mem_write(a, refs[i], 0, source, sizeof(source)) == WILL_OK);
    }
    will_mem_ref_t excess;
    address_result_t done = {0};
    assert(will_mem_alloc(a, 4096, &excess, 2000, pool_done, &done) == WILL_ERR_NO_SPACE);
    assert(!done.calls);
    will_wdsm_stats_t before, after;
    will_wdsm_stats(a, &before);
    assert(before.backing_pages == 256 && before.allocated_pages == 256 &&
           before.dirty_pages == 256 && before.resident_pages == 64);
    will_wcp_stats_t network_before, network_after;
    will_wcp_stats(nodes[1].wcp, &network_before);
    for (unsigned i = 0; i < 256; ++i) {
        assert(will_mem_read(a, refs[i], 0, dest, sizeof(dest)) == WILL_OK);
        for (unsigned j = 0; j < sizeof(dest); ++j)
            assert(dest[j] == (uint8_t)(i + j));
    }
    will_wcp_stats(nodes[1].wcp, &network_after);
    will_wdsm_stats(a, &after);
    assert(network_after.tx_frames == network_before.tx_frames);
    assert(after.segment_misses == before.segment_misses + 16 &&
           after.segment_hits == before.segment_hits + 240);
    assert(will_mem_read(a, refs[255], 4096, dest, 1) == WILL_ERR_INVALID);
    assert(will_mem_read(b, refs[254], 0, dest, 1) == WILL_ERR_REJECTED);

    done = (address_result_t){0};
    assert(will_mem_acquire(b, refs[255], 2000, pool_done, &done) == WILL_OK);
    advance(1000);
    assert(done.calls == 1 && done.status == WILL_OK);
    assert(will_mem_read(b, refs[255], 0, dest, sizeof(dest)) == WILL_OK);
    for (unsigned j = 0; j < sizeof(dest); ++j) assert(dest[j] == (uint8_t)(255 + j));
    assert(will_mem_read(a, refs[255], 0, dest, 1) == WILL_ERR_REJECTED);
    assert(will_mem_read(a, refs[254], 4095, dest, 1) == WILL_OK && dest[0] == 253);
    done = (address_result_t){0};
    assert(will_mem_free(b, refs[255], 2000, pool_done, &done) == WILL_OK);
    advance(1000);
    assert(done.calls == 1 && done.status == WILL_OK);
    done = (address_result_t){0};
    assert(will_mem_alloc(a, 4096, &excess, 2000, pool_done, &done) == WILL_OK);
    advance(1000);
    assert(done.calls == 1 && done.status == WILL_OK &&
           excess.address == refs[255].address && excess.generation != refs[255].generation);
    assert(will_mem_read(a, refs[255], 0, dest, 1) == WILL_ERR_STALE);
    assert(will_mem_read(a, excess, 0, dest, sizeof(dest)) == WILL_OK);
    for (unsigned j = 0; j < sizeof(dest); ++j) assert(!dest[j]);
    /* Node 2 normally starts at 32: with only page 0 free, it must wrap. */
    done = (address_result_t){0};
    assert(will_mem_free(a, refs[0], 2000, pool_done, &done) == WILL_OK);
    advance(300);
    assert(done.calls == 1 && done.status == WILL_OK);
    done = (address_result_t){0};
    assert(will_mem_alloc(b, 4096, &excess, 2000, pool_done, &done) == WILL_OK);
    advance(300);
    assert(done.calls == 1 && done.status == WILL_OK &&
           excess.address == refs[0].address && excess.generation != refs[0].generation);
    assert(will_mem_read(b, excess, 0, dest, sizeof(dest)) == WILL_OK);
    for (unsigned j = 0; j < sizeof(dest); ++j) assert(!dest[j]);
    printf("pool256: backing_bytes=%u allocated_pages=%u resident_pages=%u dirty_pages=%u local_pass_misses=%llu local_pass_hits=%llu local_tx_frames=0\n",
        256*4096u, after.allocated_pages, after.resident_pages, after.dirty_pages,
        (unsigned long long)(after.segment_misses-before.segment_misses),
        (unsigned long long)(after.segment_hits-before.segment_hits));
}
