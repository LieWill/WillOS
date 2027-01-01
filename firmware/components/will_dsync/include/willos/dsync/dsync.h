#ifndef WILLOS_DSYNC_DSYNC_H
#define WILLOS_DSYNC_DSYNC_H
#include "willos/dsync/core.h"
#include "willos/net/wcp.h"

typedef struct will_dsync will_dsync_t;
typedef void (*will_dsync_done_t)(void *, const will_dsync_result_t *);

/* Owner-task only. A secure, running WCP and explicit object definition are
 * required; local requests follow the same core rules as remote requests.
 * The caller owns lane and sequence allocation. Never reuse a lane/sequence
 * for another operation before resolving its outcome. The ref generation
 * must denote a separately fenced home incarnation, never an automatic boot. */
will_dsync_t *will_dsync_open(will_wcp_t *);
void will_dsync_close(will_dsync_t *);
bool will_dsync_define(will_dsync_t *, will_dsync_ref_t, bool mutex);
void will_dsync_seal(will_dsync_t *, will_dsync_ref_t);
/* Default off; enable only in a homogeneous implementation. Both peers
 * opt in; this does not modify WCP-wide ACK or authentication policy. */
typedef struct { uint64_t suppressed, confirmed; } will_dsync_short_ack_stats_t;
void will_dsync_short_ack(will_dsync_t *, bool enabled);
void will_dsync_short_ack_stats(const will_dsync_t *, will_dsync_short_ack_stats_t *);

/* False: nothing submitted. True: accepted locally; callback on terminal
 * result (may be inline for local requests), never QUEUED. The callback's
 * result pointer expires on return. A callback may signal/post work only;
 * never reenter the service/core, drive WCP, close or block. Loss/timeout does not cancel or unlock.
 * Detached operations must be resolved using the same identity/QUERY/CANCEL.
 * UNKNOWN is terminal for this callback, not proof of an operation outcome.
 * QUERY/CANCEL/retry must retain the same seq until the outcome is resolved.
 * Late UNKNOWN/INVALID/STALE may be a reply to a same-sequence query or
 * stale input and do not prove a predecessor committed. Only an authoritative
 * known committed outcome permits advancing that lane.
 * The next sequence retires the preceding terminal result at the authority.  */
bool will_dsync_submit(will_dsync_t *, const will_dsync_request_t *,
                       will_dsync_done_t, void *);
/* Owner-local bounded lifetime. Zero wait is rejected without submitting.
 * On expiry, callback receives UNKNOWN and the local ticket is retired, not
 * a remote cancellation. The legacy submit entry has a 30000 ms cap. */
bool will_dsync_submit_for(will_dsync_t *, const will_dsync_request_t *,
                           uint32_t wait_ms, will_dsync_done_t, void *);
/* Nonnull context only. True iff its callback slots were removed. */
bool will_dsync_detach(will_dsync_t *, void *ctx);
void will_dsync_poll(will_dsync_t *);
uint64_t will_dsync_deadline_ms(const will_dsync_t *);
#endif
