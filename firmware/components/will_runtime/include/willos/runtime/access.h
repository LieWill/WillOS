#ifndef WILLOS_RUNTIME_ACCESS_H
#define WILLOS_RUNTIME_ACCESS_H

#include "willos/runtime/runtime.h"

/* Application declaration, not a new consistency model or a transport API. */
typedef enum {
    WILL_ACCESS_SNAPSHOT,         /* one copy, at the owner's sampling time */
    WILL_ACCESS_REGISTERED_APPLY, /* known short nonblocking method/version */
    WILL_ACCESS_LOCAL_WRITE,      /* requires local ownership; never acquires */
    WILL_ACCESS_EXCLUSIVE,        /* caller explicitly authorizes acquire */
} will_access_intent_t;

typedef enum {
    WILL_ACCESS_LOCAL_READ, WILL_ACCESS_FETCH, WILL_ACCESS_LOCAL_METHOD,
    WILL_ACCESS_OWNER_APPLY, WILL_ACCESS_WRITE, WILL_ACCESS_ACQUIRE,
    WILL_ACCESS_KEEP_OWNER,
} will_access_route_t;

typedef struct {
    will_mem_ref_t ref;
    uint32_t offset, length;
    will_access_intent_t intent;
    bool same_snapshot; /* both original reads expressly accept one sample */
    uint32_t method, method_version; /* trusted locally installed declaration */
} will_access_request_t;

typedef struct {
    will_access_route_t route;
    will_access_request_t request;
    uint8_t requester, owner;
    uint64_t owner_epoch, leader_epoch;
    uint32_t view, term, ownership;
    uint8_t leader;
} will_access_plan_t;

/* Owner-task-only advisory snapshot. The caller must still execute the
 * recommended existing API and honor its result. LOCAL_METHOD requires an
 * equivalent, locally registered implementation; this helper never executes
 * it. No remote read is promoted to migration. APPLY IDs/epochs remain the
 * caller's original replay contract. */
will_status_t will_runtime_access_plan(will_runtime_t *, const will_access_request_t *,
                                        will_access_plan_t *);
/* Adjacent, same object, same authoritative snapshot and explicit matching
 * sampling semantics only. Re-plan immediately before using the result.
 * This merges a range, not independent-time reads or multiple objects. */
bool will_access_coalesce(const will_access_plan_t *, const will_access_plan_t *,
                          will_access_plan_t *);

/* Pure optional cost observation, not permission or a dispatch decision.
 * Measurements are application-clock stamped and include expected return
 * migration if applicable. No estimates if identity/time is stale. */
typedef struct {
    uint8_t requester, owner, leader;
    uint64_t owner_epoch, leader_epoch, observed_ms;
    uint32_t view, term, ownership, generation;
    will_gaddr_t address;
    uint32_t offset, length, method, method_version;
    will_access_route_t route;
    uint64_t total_us;
} will_access_cost_hint_t;
bool will_access_cost(const will_access_plan_t *, const will_access_cost_hint_t *,
                      uint64_t now_ms, uint64_t max_age_ms, uint64_t *us);

#endif
