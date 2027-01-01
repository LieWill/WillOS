#ifndef WILL_WCODE_WCP_ADAPTER_H
#define WILL_WCODE_WCP_ADAPTER_H
#include "willos/rpc/wcp_rpc.h"
#include "willos/wcode/pages.h"

/* The result bytes have passed the WCP RPC CRC. The loader still validates
 * manifest, ABI and authenticity before caching, relocating or executing them.
 */
will_wcp_status_t will_wcode_wcp_fetch(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t code_id, uint32_t version,
                                       uint32_t block, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx);

enum { WILL_WCODE_BLOCK_SIZE = 1024 };
typedef struct {
    will_code_unit_id_t id;
    const uint8_t *bytes;
    size_t size;
} will_wcode_blob_t;
typedef struct will_wcode_wcp will_wcode_wcp_t;
/* Optional owner-task observation of a validated page pull as it is served.
 * Only a short callback; no lifecycle/recursive transport or blocking. */
typedef void (*will_wcode_page_observer_t)(void *, uint8_t,
    const will_code_page_t *, unsigned offset, unsigned length);
typedef struct {
    const will_code_catalog_t *catalog;
    const will_code_manifest_t *pages;
    const will_wcode_blob_t *code, *images;
    size_t code_count, image_count;
    bool (*peer_ready)(void *, uint8_t);
    void (*wake)(void *);
    void *ctx;
    will_wcode_page_observer_t observed;
    void *observer_ctx;
} will_wcode_wcp_config_t;

will_wcode_wcp_t *will_wcode_wcp_create(will_wcp_t *, const will_wcode_wcp_config_t *);
void will_wcode_wcp_bind_rpc(will_wcode_wcp_t *, will_wcp_rpc_t *);
will_status_t will_wcode_wcp_stop(will_wcode_wcp_t *);
void will_wcode_wcp_destroy(will_wcode_wcp_t *);
size_t will_wcode_wcp_reply_size(void *, uint8_t, uint64_t, uint32_t, const uint8_t *, size_t);
will_wcp_rpc_result_t will_wcode_wcp_provide(void *, will_wcp_type_t, uint8_t,
    uint64_t, uint32_t, const uint8_t *, size_t, uint8_t *, size_t, size_t *);
will_wcp_status_t will_wcode_wcp_get(will_wcode_wcp_t *, will_code_unit_id_t,
    uint32_t block, uint32_t timeout_ms, will_wcp_rpc_done_t, void *);
/* Owner-task snapshot of negotiated geometry. Opt-in only. */
will_code_pull_plan_t will_wcode_wcp_page_plan(const will_wcode_wcp_t *,
    const will_code_page_t *, bool enable);
unsigned will_wcode_wcp_page_batch(const will_wcode_wcp_t *, uint8_t peer);
will_wcp_status_t will_wcode_wcp_page_request(will_wcode_wcp_t *,
    const will_code_page_t *, unsigned offset, unsigned length,
    uint32_t timeout_ms, will_wcp_rpc_done_t, void *);
bool will_wcode_wcp_ready(const will_wcode_wcp_t *);
void will_wcode_wcp_poll(will_wcode_wcp_t *);
#ifdef ESP_PLATFORM
will_status_t will_wcode_wcp_page_pull(void *, const will_code_page_t *,
                                      unsigned offset, void *, unsigned length);
/* Split loader pull. A successful begin transfers exclusive destination
 * ownership until the same task calls finish exactly once, including abort
 * paths. Begin waits for an owner submission and flush opportunity, not for
 * completion. Finish drains cancellation/timeout before returning. */
/* Owner plans and chains bounded requests; caller sleeps once and may
 * release destination only after this returns (including cancellation). */
will_status_t will_wcode_wcp_page_pull_whole(void *, const will_code_page_t *,
                                           void *, unsigned length);
will_status_t will_wcode_wcp_page_pull_whole_batched(void *, const will_code_page_t *,
                                                   void *, unsigned length,unsigned batch);
will_status_t will_wcode_wcp_page_begin(void *, const will_code_page_t *,
                                      unsigned offset, void *, unsigned length);
will_status_t will_wcode_wcp_page_finish(void *);
/* Query peer limits on the network owner task; may block the caller. */
unsigned will_wcode_wcp_page_batch_blocking(void *, const will_code_page_t *);
will_code_pull_plan_t will_wcode_wcp_page_plan_blocking(void *,
    const will_code_page_t *, bool enable);
#endif
#endif
