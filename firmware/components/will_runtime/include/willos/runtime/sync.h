#ifndef WILLOS_RUNTIME_SYNC_H
#define WILLOS_RUNTIME_SYNC_H
#include "willos/runtime/runtime.h"
#include "willos/dsync/dsync.h"

/* Application task only, never owner or ISR. Each live client owns a lane of a
 * single object ref; serialize requests on that lane. Start seq at 1; the next
 * seq retires a known authoritative terminal predecessor. Do not blindly
 * advance on UNKNOWN, QUEUED, INVALID, STALE, or OWNERDEAD: resolve the
 * original operation using QUERY/CANCEL on the same ref and lane, or stop
 * the client if the object/session is fenced. QUERY waits for terminal.
 *
 * WILL_OK: result was delivered; inspect result.status even on WILL_OK.
 * WILL_ERR_TIMEOUT: no authoritative terminal result observed; status UNKNOWN.
 * A timed-out lock might already be granted. No implicit release/cancellation.
 * Local post failures likewise leave status UNKNOWN; a fresh call may be retried
 * only with the original request ID. All output lives in the caller's task.
 *
 * Sync orders ownership of synchronization objects, not arbitrary cached WDSM
 * data. Before UNLOCK, the application must complete its WDSM publication and
 * carry the resulting marker. Before protected reads after GRANTED, obtain
 * that marker's published data/version via the WDSM application's contract.
 */
will_status_t will_sync_call(will_runtime_t *, const will_dsync_request_t *,
                             uint32_t timeout_ms, will_dsync_result_t *);

/* Typed helpers intentionally keep lane/seq explicit: no hidden counter,
 * implicit lease extension, or ambiguous "lock failed" on transport timeout. */
static inline will_status_t will_sync_signal(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t seq,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,.op=WILL_DSYNC_SIGNAL};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_wait_after(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t seq,uint64_t after,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,.op=WILL_DSYNC_WAIT_AFTER,.value=after};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_lock(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t seq,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,.op=WILL_DSYNC_LOCK};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_trylock(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t seq,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,.op=WILL_DSYNC_TRYLOCK};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_unlock(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t seq,uint64_t token,
    uint64_t marker,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=seq,.op=WILL_DSYNC_UNLOCK,.value=token,.marker=marker};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_query(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t target,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=target,.op=WILL_DSYNC_QUERY};
    return will_sync_call(r,&q,ms,out);
}
static inline will_status_t will_sync_cancel(will_runtime_t *r,
    will_dsync_ref_t ref,uint8_t lane,uint32_t target,uint32_t ms,will_dsync_result_t *out) {
    const will_dsync_request_t q={.ref=ref,.lane=lane,.seq=target,.op=WILL_DSYNC_CANCEL};
    return will_sync_call(r,&q,ms,out);
}
#endif
