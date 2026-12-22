#ifndef WILLOS_WDSM_CERTIFICATE_H
#define WILLOS_WDSM_CERTIFICATE_H

#include "willos/common/status.h"
#include "willos/common/types.h"

enum { WILL_WDSM_CERTIFICATES = 8 };

typedef struct will_wdsm_owner will_wdsm_owner_t;
typedef enum { WILL_WDSM_READ, WILL_WDSM_WRITE } will_wdsm_right_t;
typedef enum {
    WILL_WDSM_H,
    WILL_WDSM_R,
    WILL_WDSM_W,
    WILL_WDSM_T
} will_wdsm_state_t;

typedef struct {
    will_node_id_t physical_owner;
    will_page_id_t page;
    will_epoch_t master_epoch, owner_epoch;
    will_version_t view, allocation;
} will_wdsm_stamp_t;

typedef struct {
    will_wdsm_stamp_t stamp;
    will_node_id_t holder;
    will_epoch_t holder_epoch;
    will_range_t range;
    will_wdsm_right_t right;
    uint64_t generation;
    will_version_t revision;
} will_wdsm_token_t;

/* One authority table per physical page. The extent uses page-relative bytes.
 * A page is its own block for authority purposes. The caller obtains stamps
 * and holder identity from the live directory and authenticated session.
 * Serialize calls on the owner's service task. No function waits on the
 * network. No token borrows a pointer into the table. */
will_wdsm_owner_t *will_wdsm_owner_create(uint32_t page_bytes);
void will_wdsm_owner_destroy(will_wdsm_owner_t *owner);
/* Bind or update the current authority. Changing the stamp fences every token.
 * Pass NULL after a loss of authority. Retain the table for the boot lifetime
 * so generations are never recycled within the same owner epoch. */
will_status_t will_wdsm_bind(will_wdsm_owner_t *owner,
                             const will_wdsm_stamp_t *stamp);
/* Expire leases using the owner's monotonic clock. Zero duration is invalid. */
will_status_t will_wdsm_grant(will_wdsm_owner_t *owner, will_node_id_t holder,
                              will_epoch_t holder_epoch, will_range_t range,
                              will_wdsm_right_t right, uint64_t now_ms,
                              uint32_t duration_ms, will_wdsm_token_t *out);
/* Different non-overlapping extents are independent. A local read may overlap
 * an R lease. A local write requires H throughout the extent. */
will_status_t will_wdsm_local_access(will_wdsm_owner_t *owner,
                                     will_range_t range,
                                     will_wdsm_right_t right, uint64_t now_ms);
will_status_t will_wdsm_state_at(will_wdsm_owner_t *owner, uint32_t offset,
                                 uint64_t now_ms, will_wdsm_state_t *out);
/* Check a live token against the authenticated caller and a byte subrange. */
will_status_t will_wdsm_check(will_wdsm_owner_t *owner,
                              const will_wdsm_token_t *token,
                              will_node_id_t holder, will_epoch_t holder_epoch,
                              will_range_t range, will_wdsm_right_t right,
                              uint64_t now_ms);
/* Begin revocation. Only release or expiry clears the T state. */
will_status_t will_wdsm_revoke(will_wdsm_owner_t *owner,
                               const will_wdsm_token_t *token, uint64_t now_ms);
will_status_t will_wdsm_release(will_wdsm_owner_t *owner,
                                const will_wdsm_token_t *token,
                                will_node_id_t holder,
                                will_epoch_t holder_epoch, uint64_t now_ms);

typedef void (*will_wdsm_apply_t)(void *ctx, will_range_t range);
/* Apply must complete synchronously and cannot fail or call the authority.
 * After validation it runs once, followed by publishing a new revision.
 * A repeat of the last request ID with the same base revision and range
 * returns the same revision without running apply. Release is separate. */
will_status_t will_wdsm_commit(will_wdsm_owner_t *owner,
                               const will_wdsm_token_t *token,
                               will_node_id_t holder, will_epoch_t holder_epoch,
                               will_range_t range, will_request_id_t request,
                               uint64_t now_ms, will_wdsm_apply_t apply,
                               void *ctx, will_version_t *committed_revision);

#endif
