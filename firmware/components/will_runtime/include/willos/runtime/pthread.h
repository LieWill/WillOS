#pragma once
#include "willos/runtime/runtime.h"

/* Zero-initialize; a single application task owns a handle. Transferring it
 * to another task requires external synchronization. Never persist it across
 * a caller reboot. No native pointers are serialized (arguments are encoded
 * pointer-free bytes, not an arbitrary C struct). Waits require a live,
 * independently pumped owner; never call them from an ISR/owner/callback. */
typedef struct {
    will_dthread_handle_t handle;
    will_dthread_outcome_t saved;
    bool accepted, joined, released, terminal_cached;
} will_pthread_t;
/* Epoch zero resolves the first live, synchronized boot on the owner task.
 * A known nonzero epoch can also be prepared while its peer is disconnected. */
will_status_t will_pthread_create(will_runtime_t *, will_pthread_t *,
                                  will_node_id_t worker,
                                  will_epoch_t expected_worker_epoch,
                                  will_dthread_start_t, const void *arguments,
                                  size_t length, uint32_t timeout_ms);
/* One absolute budget, not per retry. If a prepared CREATE was not confirmed,
 * join can retry its exact immutable request in the same worker boot. On
 * timeout/offline/reboot out->terminal is UNKNOWN; this neither cancels nor
 * releases a live job. An observed worker failure is a successful join with
 * terminal FAILED and its separate execution error. Repeated join returns a
 * copy of the first completed join's cached value. */
will_status_t will_pthread_join(will_runtime_t *, will_pthread_t *,
                                will_dthread_outcome_t *out,
                                uint32_t timeout_ms);
will_status_t will_pthread_cancel(will_runtime_t *, will_pthread_t *,
                                  uint32_t timeout_ms);
/* A successful join posts bounded best-effort cleanup without waiting for
 * the FORGET RPC. Only an explicit successful release confirms cleanup in the
 * application handle; it is safe to retry an already performed FORGET.
 * A successful release permits resetting the handle to {0} and reusing it. */
will_status_t will_pthread_release(will_runtime_t *, will_pthread_t *,
                                   uint32_t timeout_ms);
