#include "willos/wcode/wcp_adapter.h"
#include "willos/wcode/elf.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdatomic.h>
enum { EMPTY, CLAIMED, QUEUED, WAITING, DONE, CLOSED };
typedef struct {
    atomic_uint phase;
    const will_code_page_t *page;
    void *dest;
    unsigned offset, length, total;
    bool query_batch, plan_enabled, dispatch, whole;
    will_code_pull_plan_t plan;
    will_status_t status;
    TaskHandle_t owner;
    _Atomic(TaskHandle_t) client;
    StaticSemaphore_t storage, dispatch_storage;
    SemaphoreHandle_t signal, dispatched;
} page_request_t;
#endif

struct will_wcode_wcp {
    will_wcp_t *net;
    will_wcp_rpc_t *rpc;
    will_wcode_wcp_config_t config;
#ifdef ESP_PLATFORM
    atomic_bool closing;
    page_request_t request;
#else
    bool closing;
#endif
};

static bool peer_ready(const will_wcode_wcp_t *service, uint8_t peer) {
    return service && !service->closing &&
           service->config.peer_ready(service->config.ctx, peer);
}


will_wcp_status_t will_wcode_wcp_fetch(will_wcp_rpc_t *rpc, uint8_t peer,
                                       uint64_t code_id, uint32_t version,
                                       uint32_t block, uint64_t timeout_ms,
                                       will_wcp_rpc_done_t done, void *ctx) {
    uint8_t body[4];
    will_wcp_write_le(body, block, sizeof(body));
    return will_wcp_rpc_request(rpc, peer, WILL_WCP_CODE_REQ, code_id, version,
                                body, sizeof(body), timeout_ms, done, ctx);
}

static bool validate_images(const will_wcode_wcp_config_t *config, uint8_t local) {
    if ((!config->catalog && config->code_count) ||
        (config->code_count && !config->code) ||
        (config->catalog &&
         will_wcode_catalog_validate(config->catalog) != WILL_OK) ||
        config->code_count > WILL_WCODE_MAX_UNITS)
        return false;
    for (size_t i = 0; i < config->code_count; ++i) {
        const will_wcode_blob_t *image = &config->code[i];
        const will_code_unit_t *unit =
            will_wcode_unit(config->catalog, image->id);
        if (!unit || unit->provider != local ||
            (i && config->code[i - 1].id >= image->id) ||
            !will_wcode_matches_digest(unit, image->bytes, image->size))
            return false;
    }
    return true;
}

static bool validate_page_images(const will_wcode_wcp_config_t *config, uint8_t local) {
    const will_code_manifest_t *manifest = config->pages;
    if (!manifest)
        return !config->image_count;
    if (will_wcode_manifest_validate(manifest) != WILL_OK ||
        config->image_count > manifest->count ||
        (config->image_count && !config->images))
        return false;
    uint32_t registered = 0;
    for (size_t i = 0; i < config->image_count; ++i) {
        const will_wcode_blob_t *image = config->images + i;
        unsigned slot = 0;
        while (slot < manifest->count &&
               manifest->pages[slot].unit.id != image->id)
            ++slot;
        if (slot == manifest->count)
            return false;
        const will_code_page_t *page = manifest->pages + slot;
        uint32_t bit = UINT32_C(1) << slot;
        if ((registered & bit) ||
            page->unit.provider != local ||
            !will_wcode_page_matches_digest(page, image->bytes, image->size))
            return false;
        registered |= bit;
    }
    return true;
}

will_wcode_wcp_t *will_wcode_wcp_create(will_wcp_t *net,
                                          const will_wcode_wcp_config_t *config) {
    if (!net || !config || !config->peer_ready ||
        !validate_images(config, will_wcp_local_id(net)) ||
        !validate_page_images(config, will_wcp_local_id(net)))
        return NULL;
    will_wcode_wcp_t *service = calloc(1, sizeof(*service));
    if (!service)
        return NULL;
    service->net = net;
    service->config = *config;
#ifdef ESP_PLATFORM
    atomic_init(&service->closing, false);
    atomic_init(&service->request.phase, EMPTY);
    atomic_init(&service->request.client, NULL);
    service->request.owner = xTaskGetCurrentTaskHandle();
    service->request.signal =
        xSemaphoreCreateBinaryStatic(&service->request.storage);
    service->request.dispatched =
        xSemaphoreCreateBinaryStatic(&service->request.dispatch_storage);
    if (!service->request.signal || !service->request.dispatched) {
        if (service->request.signal) vSemaphoreDelete(service->request.signal);
        if (service->request.dispatched) vSemaphoreDelete(service->request.dispatched);
        free(service);
        return NULL;
    }
#endif
    return service;
}

void will_wcode_wcp_bind_rpc(will_wcode_wcp_t *service, will_wcp_rpc_t *rpc) {
    service->rpc = rpc;
}

/* Resolve an immutable, verified page slice. This performs the same identity,
 * range and membership checks for sizing and filling; no observer/copy during
 * sizing, and no borrowed pointer escapes the owner-task provider call. */
static will_wcp_rpc_result_t page_slice(will_wcode_wcp_t *service, uint8_t peer,
    uint64_t object, uint32_t version, const uint8_t *in, size_t size,
    const will_code_page_t **page, const uint8_t **bytes, size_t *amount_out) {
    if (!service || !peer_ready(service,peer) || !in || size != 48 || object > UINT32_MAX)
        return WILL_WCP_RPC_DENIED;
    uint32_t base=will_wcp_read_le(in,4), start=will_wcp_read_le(in+4,4);
    unsigned amount=will_wcp_read_le(in+8,4);
    const will_code_page_t *p=will_wcode_lookup(service->config.pages,base);
    if (!p || base!=p->unit.logical_address || object!=p->unit.id || version!=p->unit.version ||
        p->unit.abi!=will_wcp_read_le(in+12,4) || memcmp(in+16,p->unit.sha256,32) ||
        !amount || start>=p->unit.byte_size || amount>p->unit.byte_size-start)
        return WILL_WCP_RPC_DENIED;
    for (size_t i=0;i<service->config.image_count;++i) {
        const will_wcode_blob_t *im=service->config.images+i;
        if (im->id==object && im->size==p->unit.byte_size && im->bytes) {
            *page=p; *bytes=im->bytes+start; *amount_out=amount;
            return WILL_WCP_RPC_OK;
        }
    }
    return WILL_WCP_RPC_MISSING;
}
size_t will_wcode_wcp_reply_size(void *ctx, uint8_t peer, uint64_t object, uint32_t version,
    const uint8_t *in, size_t size) {
    const will_code_page_t *page; const uint8_t *bytes; size_t amount=0;
    return page_slice(ctx,peer,object,version,in,size,&page,&bytes,&amount)==WILL_WCP_RPC_OK ? amount : 0;
}

will_wcp_rpc_result_t will_wcode_wcp_provide(void *ctx, will_wcp_type_t op, uint8_t peer,
                                   uint64_t object, uint32_t version,
                                   const uint8_t *input, size_t size,
                                   uint8_t *out, size_t capacity,
                                   size_t *length) {
    will_wcode_wcp_t *service = ctx;
    if (!peer_ready(service, peer) || !input || !out || !length || op != WILL_WCP_CODE_REQ ||
        object > UINT32_MAX || (size != 4 && size != 48))
        return WILL_WCP_RPC_DENIED;
    if (size == 48) {
        const will_code_page_t *page; const uint8_t *bytes; size_t amount=0;
        /* Preserve DENIED for insufficient output capacity even if image absent. */
        if (will_wcp_read_le(input+8,4)>capacity) return WILL_WCP_RPC_DENIED;
        will_wcp_rpc_result_t result=page_slice(service,peer,object,version,input,size,&page,&bytes,&amount);
        if (result != WILL_WCP_RPC_OK) return result;
        memcpy(out,bytes,amount); *length=amount;
        if (service->config.observed)
            service->config.observed(service->config.observer_ctx,peer,page,
                                      will_wcp_read_le(input+4,4),amount);
        return WILL_WCP_RPC_OK;
    }
    const will_code_unit_t *unit = will_wcode_unit(service->config.catalog, object);
    if (!unit || unit->version != version)
        return WILL_WCP_RPC_MISSING;
    const uint64_t offset =
        will_wcp_read_le(input, 4) * WILL_WCODE_BLOCK_SIZE;
    for (size_t i = 0; i < service->config.code_count; ++i) {
        const will_wcode_blob_t *image = &service->config.code[i];
        if (image->id != unit->id)
            continue;
        if (offset >= image->size)
            return WILL_WCP_RPC_MISSING;
        size_t amount = image->size - (size_t)offset;
        if (amount > WILL_WCODE_BLOCK_SIZE)
            amount = WILL_WCODE_BLOCK_SIZE;
        if (amount > capacity)
            return WILL_WCP_RPC_DENIED;
        memcpy(out, image->bytes + (size_t)offset, amount);
        *length = amount;
        return WILL_WCP_RPC_OK;
    }
    return WILL_WCP_RPC_MISSING;
}

will_wcp_status_t will_wcode_wcp_get(will_wcode_wcp_t *service,
                                    will_code_unit_id_t id, uint32_t block,
                                    uint32_t timeout, will_wcp_rpc_done_t done,
                                    void *ctx) {
    if (!service || service->closing)
        return WILL_WCP_OFFLINE;
    const will_code_unit_t *unit = will_wcode_unit(service->config.catalog, id);
    if (!unit)
        return WILL_WCP_NOT_FOUND;
    if ((uint64_t)block * WILL_WCODE_BLOCK_SIZE >= unit->byte_size)
        return WILL_WCP_INVALID;
    if (!peer_ready(service, unit->provider))
        return WILL_WCP_OFFLINE;
    return will_wcode_wcp_fetch(service->rpc, unit->provider, id, unit->version,
                                block, timeout, done, ctx);
}

unsigned will_wcode_wcp_page_batch(const will_wcode_wcp_t *r, uint8_t peer) {
    will_wcp_peer_limits_t l;
    if (!r || !will_wcp_peer_limits(r->net, peer, &l) || l.max_message <= 5)
        return 0;
    /* max_message is constrained by the negotiated payload stride, the
     * 64-fragment reassembly limit and WCP's message buffer. Reserve the
     * larger RPC response header even for compact peers, and align writes. */
    unsigned n = l.max_message - 5;
    if (n > 8192)
        n = 8192;
    return n & ~3u;
}
will_code_pull_plan_t will_wcode_wcp_page_plan(const will_wcode_wcp_t *r,
    const will_code_page_t *p, bool enable) {
    will_wcp_peer_limits_t l;
    if (!r || !p || r->closing ||
        !will_wcp_peer_limits(r->net, p->unit.provider, &l) || l.max_message <= 5)
        return (will_code_pull_plan_t){0};
    const unsigned batch = (l.max_message > 8197 ? 8192 : l.max_message - 5) & ~3u;
    return will_wcode_plan_page(p->unit.byte_size, batch, l.single_payload,
        l.payload_stride, l.compact ? 1 : 5,
        enable);
}
will_wcp_status_t
will_wcode_wcp_page_request(will_wcode_wcp_t *r, const will_code_page_t *p,
                          unsigned offset, unsigned length, uint32_t timeout,
                          will_wcp_rpc_done_t done, void *ctx) {
    if (!r || r->closing)
        return WILL_WCP_OFFLINE;
    if (!p || !length || offset >= p->unit.byte_size ||
        length > p->unit.byte_size - offset ||
        length > will_wcode_wcp_page_batch(r, p->unit.provider))
        return WILL_WCP_INVALID;
    if (!peer_ready(r, p->unit.provider))
        return WILL_WCP_OFFLINE;
    uint8_t body[48];
    will_wcp_write_le(body, p->unit.logical_address, 4);
    will_wcp_write_le(body + 4, offset, 4);
    will_wcp_write_le(body + 8, length, 4);
    will_wcp_write_le(body + 12, p->unit.abi, 4);
    memcpy(body + 16, p->unit.sha256, 32);
    return will_wcp_rpc_request(r->rpc, p->unit.provider, WILL_WCP_CODE_REQ,
                                p->unit.id, p->unit.version, body, sizeof body,
                                timeout, done, ctx);
}

#ifdef ESP_PLATFORM
static void page_done(page_request_t *q, will_status_t status) {
    q->status = status;
    q->dest = NULL;
    q->phase = DONE;
    xSemaphoreGive(q->signal);
}

static void page_reply(will_wcp_rpc_result_t rc, const uint8_t *data,
                       size_t len, void *ctx) {
    will_wcode_wcp_t *r = ctx;
    page_request_t *q = &r->request;
    if (r->closing) {
        page_done(q, WILL_ERR_CANCELLED);
        return;
    }
    will_status_t status =
        rc == WILL_WCP_RPC_TIMEOUT ? WILL_ERR_TIMEOUT : WILL_ERR_REJECTED;
    if (rc == WILL_WCP_RPC_OK && len == q->length) {
        memcpy(q->dest, data, len);
        status = WILL_OK;
        if(q->whole) {
            q->offset+=(unsigned)len;
            if(q->offset<q->total) {
                q->dest=(uint8_t *)q->dest+len;
                q->length=0;
                /* Next RPC is submitted by the owner poll, never from the
                 * transport receive callback. Only the final chunk wakes
                 * the loader, and its buffer remains borrowed until finish. */
                q->phase=QUEUED;
                if(r->config.wake)r->config.wake(r->config.ctx);
                return;
            }
        }
    }
    page_done(q, status);
}

void will_wcode_wcp_poll(will_wcode_wcp_t *r) {
    page_request_t *q = &r->request;
    if (r->closing || q->phase != QUEUED)
        return;
    q->phase = WAITING;
    if (q->query_batch) {
        q->plan = will_wcode_wcp_page_plan(r, q->page, q->plan_enabled);
        page_done(q, WILL_OK);
        return;
    }
    if(q->whole) {
        if(!q->offset&&!q->plan.batch)q->plan=will_wcode_wcp_page_plan(r,q->page,true);
        q->length=will_wcode_plan_length(&q->plan,q->total,q->offset);
        if(!q->length||q->length>q->total-q->offset) {
            page_done(q,WILL_ERR_OFFLINE);
            return;
        }
    }
    const bool dispatch = q->dispatch;
    will_wcp_status_t rc = will_wcode_wcp_page_request(
        r, q->page, q->offset, q->length, 3000, page_reply, r);
    if (rc != WILL_WCP_OK)
        page_done(q, rc == WILL_WCP_BUSY ? WILL_ERR_BUSY : WILL_ERR_OFFLINE);
    else if (dispatch)
        /* The loader can be higher priority than this owner. Give the queued
         * RPC a transport flush opportunity before unblocking it to write
         * Flash. This is not an on-air/ACK guarantee. This is the owner task,
         * outside a receive callback, and the regular flush can run again. */
        will_wcp_flush(r->net);
    if (dispatch)
        xSemaphoreGive(q->dispatched);
}

static will_status_t page_begin(void *ctx, const will_code_page_t *p,
                                unsigned offset, void *out, unsigned n,
                                bool dispatch,bool whole,unsigned fixed_batch) {
    will_wcode_wcp_t *r = ctx;
    if (!r || !p || !out || offset >= p->unit.byte_size || !n ||
        n > p->unit.byte_size - offset || (whole&&(offset||n!=p->unit.byte_size||
           n>WILL_CODE_SIZE||dispatch)) || (fixed_batch&&(!whole||fixed_batch>8192||fixed_batch%4)) || xPortInIsrContext() ||
        xTaskGetCurrentTaskHandle() == r->request.owner)
        return WILL_ERR_INVALID;
    if (r->closing)
        return WILL_ERR_CANCELLED;
    page_request_t *q = &r->request;
    unsigned idle = EMPTY;
    if (!atomic_compare_exchange_strong(&q->phase, &idle, CLAIMED))
        return idle == CLOSED ? WILL_ERR_CANCELLED : WILL_ERR_BUSY;
    if (r->closing) {
        q->phase = EMPTY;
        return WILL_ERR_CANCELLED;
    }
    q->client = xTaskGetCurrentTaskHandle();
    q->query_batch = false;
    q->dispatch = dispatch;
    q->whole=whole;
    const will_code_page_t *local =
        will_wcode_lookup(r->config.pages, p->unit.logical_address);
    if (local && local->unit.logical_address == p->unit.logical_address &&
        local->unit.id == p->unit.id && local->unit.abi == p->unit.abi &&
        local->unit.version == p->unit.version &&
        local->unit.provider == p->unit.provider &&
        !memcmp(local->unit.sha256, p->unit.sha256, sizeof(p->unit.sha256))) {
        for (size_t i = 0; i < r->config.image_count; i++) {
            const will_wcode_blob_t *im = r->config.images + i;
            if (im->id != p->unit.id || im->size != p->unit.byte_size)
                continue;
            memcpy(out, im->bytes + offset, n);
            page_done(q, WILL_OK);
            return WILL_OK;
        }
    }
    q->page = p;
    q->dest = out;
    q->offset = offset;
    q->length = whole?0:n;
    q->total = n;
    q->plan=(will_code_pull_plan_t){.batch=fixed_batch};
    q->phase = QUEUED;
    if (r->config.wake)
        r->config.wake(r->config.ctx);
    if (dispatch) {
        while (xSemaphoreTake(q->dispatched, portMAX_DELAY) != pdTRUE) {}
        /* Known synchronous submission error: consume the completion before
         * returning failure, so the caller owns no outstanding request. */
        if (q->phase == DONE && q->status != WILL_OK)
            return will_wcode_wcp_page_finish(r);
    }
    return WILL_OK;
}

will_status_t will_wcode_wcp_page_begin(void *ctx, const will_code_page_t *p,
                                       unsigned offset, void *out, unsigned n) {
    return page_begin(ctx, p, offset, out, n, true,false,0);
}

will_status_t will_wcode_wcp_page_finish(void *ctx) {
    will_wcode_wcp_t *r = ctx;
    if (!r || xPortInIsrContext())
        return WILL_ERR_INVALID;
    page_request_t *q = &r->request;
    if (q->client != xTaskGetCurrentTaskHandle())
        return WILL_ERR_INVALID;
    /* Always consume the completion signal, even if phase is already DONE.
     * RPC has a 3s owner-serviced timeout; stop cancels on the owner.
     * Never relinquish the destination while a callback can still write it. */
    while (xSemaphoreTake(q->signal, portMAX_DELAY) != pdTRUE) {}
    will_status_t result = q->status;
    q->client = NULL;
    q->phase = EMPTY;
    return result;
}

will_status_t will_wcode_wcp_page_pull(void *ctx, const will_code_page_t *p,
                                     unsigned offset, void *out, unsigned n) {
    will_status_t result = page_begin(ctx, p, offset, out, n, false,false,0);
    return result == WILL_OK ? will_wcode_wcp_page_finish(ctx) : result;
}

will_status_t will_wcode_wcp_page_pull_whole(void *ctx,const will_code_page_t *p,
                                           void *out,unsigned n) {
    return will_wcode_wcp_page_pull_whole_batched(ctx,p,out,n,0);
}
will_status_t will_wcode_wcp_page_pull_whole_batched(void *ctx,const will_code_page_t *p,
                                                   void *out,unsigned n,unsigned batch) {
    will_status_t result=page_begin(ctx,p,0,out,n,false,true,batch);
    return result==WILL_OK?will_wcode_wcp_page_finish(ctx):result;
}

unsigned will_wcode_wcp_page_batch_blocking(void *ctx,
                                           const will_code_page_t *p) {
    return will_wcode_wcp_page_plan_blocking(ctx, p, false).batch;
}
will_code_pull_plan_t will_wcode_wcp_page_plan_blocking(void *ctx,
                                           const will_code_page_t *p, bool enable) {
    will_code_pull_plan_t none = {0};
    will_wcode_wcp_t *r = ctx;
    if (!r || !p || xPortInIsrContext() ||
        xTaskGetCurrentTaskHandle() == r->request.owner || r->closing)
        return none;
    page_request_t *q = &r->request;
    unsigned idle = EMPTY;
    if (!atomic_compare_exchange_strong(&q->phase, &idle, CLAIMED))
        return none;
    if (r->closing) {
        q->phase = EMPTY;
        return none;
    }
    q->page = p;
    q->query_batch = true;
    q->dispatch = false;
    q->whole=false;
    q->plan_enabled = enable;
    q->plan = none;
    q->phase = QUEUED;
    if (r->config.wake)
        r->config.wake(r->config.ctx);
    while (xSemaphoreTake(q->signal, portMAX_DELAY) != pdTRUE) {}
    will_code_pull_plan_t result = q->status == WILL_OK ? q->plan : none;
    q->phase = EMPTY;
    return result;
}

bool will_wcode_wcp_ready(const will_wcode_wcp_t *service) {
    return service && !service->closing && service->request.phase == QUEUED;
}
#else
void will_wcode_wcp_poll(will_wcode_wcp_t *service) { (void)service; }

bool will_wcode_wcp_ready(const will_wcode_wcp_t *service) {
    (void)service;
    return false;
}
#endif

will_status_t will_wcode_wcp_stop(will_wcode_wcp_t *service) {
    if (!service)
        return WILL_OK;
    service->closing = true;
#ifdef ESP_PLATFORM
    page_request_t *q = &service->request;
    unsigned phase = atomic_load(&q->phase);
    /* Cancel detaches the request and invokes page_reply inline. */
    if (phase == QUEUED) {
        const bool dispatch = q->dispatch;
        page_done(q, WILL_ERR_CANCELLED);
        if (dispatch) xSemaphoreGive(q->dispatched);
    } else if (phase == WAITING &&
               !will_wcp_rpc_cancel(service->rpc, page_reply, service))
        page_done(q, WILL_ERR_CANCELLED);
    unsigned idle = EMPTY;
    if (!atomic_compare_exchange_strong(&q->phase, &idle, CLOSED) && idle != CLOSED)
        return WILL_ERR_BUSY;
#endif
    return WILL_OK;
}

void will_wcode_wcp_destroy(will_wcode_wcp_t *service) {
    if (!service)
        return;
#ifdef ESP_PLATFORM
    vSemaphoreDelete(service->request.signal);
    vSemaphoreDelete(service->request.dispatched);
#endif
    free(service);
}
