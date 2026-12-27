/* The service thread polls both endpoints. Time only the user's load,
 * including a possible exception, not admission to will_vmem_run. */
static will_mem_ref_t refs[7];
static atomic_bool worker_done;
static int64_t load_us;
static void load_probe(void *ptr, uint32_t size, void *ctx) {
    assert(size == OBJECT);
    int64_t t = esp_timer_get_time();
    uint8_t value = *(volatile uint8_t *)ptr;
    load_us = esp_timer_get_time() - t;
    assert(value == (ctx ? 0 : 7));
}
static void fault_worker(void *ctx) {
    if (!ctx) {
        assert(will_vmem_run(nodes[1].memory, ref, 3000, load_probe, NULL) == WILL_OK);
        printf("remote fault us=%lld\n", (long long)load_us);
    } else {
        unsigned hits=0, faults=0;
        int64_t sum=0;
        for (unsigned k=0;k<32;k++) {
            unsigned i=(k/2)%4*2;
            will_pma_stats_t before = will_pma_stats();
            bool hit=before.allowed & (1u<<i);
            assert(will_vmem_run(nodes[1].memory, refs[i], 3000, load_probe,
                                 i ? ctx : NULL) == WILL_OK);
            assert(will_pma_stats().misses == before.misses + !hit);
            if (hit) hits++;
            else { faults++; sum+=load_us; }
        }
        will_pma_stats_t s=will_pma_stats();
        assert(faults && hits && s.eligible==0x55 && s.resident==0x55);
        printf("local hits=%u faults=%u mean_us=%lld resident=%x drops=%u\n",
               hits,faults,(long long)(sum/faults),s.resident,s.drops);
    }
    worker_done=true;
    vTaskDelete(NULL);
}
static void run_worker(void *ctx) {
    worker_done=false;
    assert(xTaskCreate(fault_worker,"fault",8192,ctx,3,NULL)==pdPASS);
    int64_t end=esp_timer_get_time()+8000000;
    while (!worker_done) {
        assert(esp_timer_get_time()<end);
        poll_nodes();
    }
}
static void pressure(void) {
    refs[0]=ref;
    for(unsigned i=1;i<7;i++) {
        assert(will_mem_alloc(nodes[1].memory,OBJECT,&refs[i],3000,complete,NULL)==WILL_OK);
        await_commit(3+i);
        assert(refs[i].address==ref.address+i*PAGE_BYTES);
    }
    for(unsigned i=1;i<7;i+=2) {
        assert(will_mem_free(nodes[1].memory,refs[i],3000,complete,NULL)==WILL_OK);
        await_commit(10+i/2);
        assert(!(will_pma_stats().allowed & (1u<<i)));
    }
    for(int i=0;i<60;i++) poll_nodes();
    run_worker(refs);
}
