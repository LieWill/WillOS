#include "runtime_probe.h"
#include "willos/runtime/transport.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { BASE = 0x10000000, SIZE = 4096, LAST = 255, FIRST_WORKER = 32 };
enum phase { INIT, FILL, SCAN, RELEASE_ZERO, TAKE, MODIFY, RELEASE_32,
             RETURN, VERIFY, RELEASE_LAST, DONE };
typedef struct {
    will_runtime_t *rt;
    unsigned id, index, expected;
    enum phase phase;
    bool pending, finished;
    uint64_t start;
    int64_t sent;
    will_mem_ref_t ref;
    will_wdsm_stats_t before;
} probe_t;
static uint8_t data[SIZE];

static will_mem_ref_t ref(unsigned i) {
    return (will_mem_ref_t){BASE + SIZE * i, 1};
}

static void finish(probe_t *p, bool pass, int why) {
    if (p->finished) return;
    p->finished = true;
    printf("pool256,result,%u,%s,phase=%u,index=%u,reason=%d,min_internal=%u,min_psram=%u,largest_internal=%u,largest_psram=%u,stack=%u\n",
           p->id, pass ? "PASS" : "FAIL", p->phase, p->index, why,
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static uint8_t pattern(unsigned page, unsigned i, bool inverted) {
    return (uint8_t)((page + i * 17 + (i >> 8)) ^ (inverted ? 255 : 0));
}

static bool transfer(probe_t *p, unsigned page, bool write, bool inverted) {
    will_wdsm_memory_t *m = will_runtime_memory(p->rt);
    if (!write && will_mem_read(m, ref(page), 0, data, SIZE) != WILL_OK)
        return false;
    for (unsigned i = 0; i < SIZE; ++i) {
        uint8_t b = pattern(page, i, inverted);
        if (write) data[i] = b;
        else if (data[i] != b) return false;
    }
    return !write || will_mem_write(m, ref(page), 0, data, SIZE) == WILL_OK;
}

static void complete(will_status_t status, will_page_id_t page, void *ctx) {
    probe_t *p = ctx;
    if (!p->pending || status != WILL_OK || page != p->expected) {
        finish(p, false, status ? status : -1);
        return;
    }
    p->pending = false;
    if (p->phase == FILL) {
        if (p->ref.address != ref(page).address || p->ref.generation != 1 ||
            !transfer(p, page, true, false)) {
            finish(p, false, -2);
            return;
        }
        if (p->id == 2) {
            printf("pool256,worker_first,%u\n", (unsigned)page);
            p->phase = TAKE;
        } else {
            if (++p->index == FIRST_WORKER) ++p->index;
            if (p->index > LAST) {
                will_wdsm_stats(will_runtime_memory(p->rt), &p->before);
                p->index = 0;
                p->phase = SCAN;
            }
        }
        return;
    }
    if (p->phase == TAKE || p->phase == RETURN)
        printf("pool256,acquired,%u,page=255,us=%" PRId64 "\n",
               p->id, esp_timer_get_time() - p->sent);
    if (p->phase == RELEASE_ZERO) p->phase = RETURN;
    else if (p->phase == RELEASE_32) p->phase = DONE;
    else ++p->phase;
}

static bool query(probe_t *p, unsigned page, unsigned owner, unsigned generation) {
    will_page_entry_t e;
    return will_gaddr_query(will_runtime_addresses(p->rt), page, &e) == WILL_OK &&
           e.owner == owner && e.generation == generation &&
           e.state == (owner ? WILL_PAGE_OWNED : WILL_PAGE_FREE);
}

static void tick(will_wcp_t *net, uint64_t now, void *ctx) {
    (void)net;
    probe_t *p = ctx;
    will_runtime_update(p->rt, now);
    if (p->finished) return;
    if (!p->start) p->start = now;
    if (now - p->start > 90000) {
        finish(p, false, WILL_ERR_TIMEOUT);
        return;
    }
    if (p->pending || will_runtime_state(p->rt) != WILL_RUNTIME_ACTIVE) return;
    will_wdsm_memory_t *m = will_runtime_memory(p->rt);
    will_wdsm_stats_t s;
    will_status_t rc;
    switch (p->phase) {
    case INIT:
        will_wdsm_stats(m, &s);
        if (s.backing_pages != 256) { finish(p, false, -3); return; }
        if (p->id == 1 && !query(p, FIRST_WORKER, 2, 1)) return;
        p->index = p->id == 1 ? 0 : FIRST_WORKER;
        p->phase = FILL;
        return;
    case FILL:
        p->expected = p->index;
        p->pending = true;
        rc = will_mem_alloc(m, SIZE, &p->ref, 5000, complete, p);
        break;
    case SCAN:
        if (p->index <= LAST) {
            unsigned i = p->index++;
            if (i != FIRST_WORKER && !transfer(p, i, false, false))
                finish(p, false, -4);
            return;
        }
        will_wdsm_stats(m, &s);
        printf("pool256,scan,allocated=%u,resident=%u,dirty=%u,hits=%llu,misses=%llu,replacements=%llu\n",
               s.allocated_pages, s.resident_pages, s.dirty_pages,
               (unsigned long long)(s.segment_hits - p->before.segment_hits),
               (unsigned long long)(s.segment_misses - p->before.segment_misses),
               (unsigned long long)(s.segment_replacements - p->before.segment_replacements));
        if (s.allocated_pages != 255 || s.resident_pages != 64 || s.dirty_pages != 255 ||
            s.segment_hits - p->before.segment_hits != 239 ||
            s.segment_misses - p->before.segment_misses != 16 ||
            s.segment_replacements - p->before.segment_replacements != 16 ||
            will_mem_alloc(m, SIZE, &p->ref, 5000, complete, p) != WILL_ERR_NO_SPACE) {
            finish(p, false, -5);
            return;
        }
        will_runtime_background_t gate;
        bool allowed = will_runtime_background_sample(p->rt, &gate);
        printf("pool256,background,%u,allowed=%u,reasons=%lu,internal=%lu,largest=%lu,p0=%u,control=%u,large_free=%u,rx_free=%u\n",
               p->id,(unsigned)allowed,(unsigned long)gate.reasons,
               (unsigned long)gate.internal_free,(unsigned long)gate.largest_internal,
               (unsigned)gate.link.lane_depth[0],(unsigned)gate.link.control_queued,
               (unsigned)gate.link.large_free,(unsigned)gate.link.rx_free);
        p->phase = RELEASE_ZERO;
        return;
    case RELEASE_ZERO:
    case RELEASE_32:
    case RELEASE_LAST:
        p->expected = p->phase == RELEASE_ZERO ? 0 :
                      p->phase == RELEASE_32 ? FIRST_WORKER : LAST;
        p->pending = true;
        rc = will_mem_free(m, ref(p->expected), 5000, complete, p);
        break;
    case TAKE:
    case RETURN:
        // The peer releases a marker only after finishing the writes to page 255.
        if (!query(p, p->id == 2 ? 0 : FIRST_WORKER, 0, 2) ||
            !query(p, LAST, 3 - p->id, 1)) return;
        p->expected = LAST;
        p->pending = true;
        p->sent = esp_timer_get_time();
        rc = will_mem_acquire(m, ref(LAST), 5000, complete, p);
        break;
    case MODIFY:
        if (!transfer(p, FIRST_WORKER, false, false) ||
            !transfer(p, LAST, false, false) || !transfer(p, LAST, true, true))
            finish(p, false, -6);
        else p->phase = RELEASE_32;
        return;
    case VERIFY:
        if (!transfer(p, LAST, false, true)) finish(p, false, -7);
        else p->phase = RELEASE_LAST;
        return;
    case DONE:
        if (query(p, LAST, 0, 2))
            finish(p, will_mem_read(m, ref(LAST), 0, data, 1) != WILL_OK, 0);
        return;
    default:
        finish(p, false, -8);
        return;
    }
    if (rc != WILL_OK) {
        p->pending = false;
        if (rc != WILL_ERR_BUSY) finish(p, false, rc);
    }
}

void bench_runtime(const bench_profile_t *profile) {
    probe_t p = {.id = profile->wcp.local_id};
    const will_runtime_config_t config = {
        .network = profile->wcp, .master = profile->master, .roster = profile->roster,
        .base = BASE, .page_size = SIZE, .job_priority = 3,
    };
    if (profile->master != 1 || profile->roster != 3 || !profile->wcp.secure ||
        !(p.rt = will_runtime_open(&config))) {
        finish(&p, false, -9);
        return;
    }
    printf("pool256,start,%u\n", p.id);
    while (will_wcp_espnow_step(will_runtime_transport(p.rt), tick, &p)) {}
    finish(&p, false, WILL_ERR_IO);
    while (will_runtime_close(p.rt) == WILL_ERR_BUSY) vTaskDelay(1);
}
