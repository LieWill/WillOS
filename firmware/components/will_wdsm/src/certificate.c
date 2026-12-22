#include "certificate_internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    will_wdsm_token_t token;
    uint64_t deadline;
    will_request_id_t last_request;
    will_version_t last_base;
    will_range_t last_range;
    bool revoking;
} grant_t;

struct will_wdsm_owner {
    will_wdsm_stamp_t stamp;
    uint32_t page_bytes;
    uint64_t generation, now;
    bool available;
    grant_t grants[WILL_WDSM_CERTIFICATES];
};

static bool same_stamp(const will_wdsm_stamp_t *a, const will_wdsm_stamp_t *b) {
    return a->physical_owner == b->physical_owner && a->page == b->page &&
           a->master_epoch == b->master_epoch &&
           a->owner_epoch == b->owner_epoch && a->view == b->view &&
           a->allocation == b->allocation;
}

static bool valid_right(will_wdsm_right_t right) {
    return right == WILL_WDSM_READ || right == WILL_WDSM_WRITE;
}

static bool overlaps(will_range_t a, will_range_t b) {
    return a.offset < b.offset + b.length && b.offset < a.offset + a.length;
}

static bool includes(will_range_t whole, will_range_t part) {
    return part.offset >= whole.offset &&
           part.offset + part.length <= whole.offset + whole.length;
}

static will_status_t advance_clock(will_wdsm_owner_t *owner, uint64_t now) {
    if (!owner || now < owner->now)
        return WILL_ERR_INVALID;
    if (!owner->available)
        return WILL_ERR_OFFLINE;
    owner->now = now;
    for (size_t i = 0; i < WILL_WDSM_CERTIFICATES; ++i)
        if (owner->grants[i].deadline <= now)
            owner->grants[i] = (grant_t){0};
    return WILL_OK;
}

will_wdsm_owner_t *will_wdsm_owner_create(uint32_t page_bytes) {
    if (!page_bytes)
        return NULL;
    will_wdsm_owner_t *owner = calloc(1, sizeof(*owner));
    if (owner)
        owner->page_bytes = page_bytes;
    return owner;
}

void will_wdsm_owner_destroy(will_wdsm_owner_t *owner) { free(owner); }

will_status_t will_wdsm_bind(will_wdsm_owner_t *owner,
                             const will_wdsm_stamp_t *stamp) {
    if (!owner ||
        (stamp && (!stamp->physical_owner || !stamp->master_epoch ||
                   !stamp->owner_epoch || !stamp->view || !stamp->allocation)))
        return WILL_ERR_INVALID;
    if (!stamp || !owner->available || !same_stamp(stamp, &owner->stamp))
        memset(owner->grants, 0, sizeof(owner->grants));
    owner->available = stamp != NULL;
    if (stamp)
        owner->stamp = *stamp;
    return WILL_OK;
}

will_status_t wdsm_bind_extent(will_wdsm_owner_t *owner,
                               const will_wdsm_stamp_t *stamp, uint32_t size) {
    if (!owner || !stamp || !size || owner->available)
        return WILL_ERR_INVALID;
    will_status_t status = will_wdsm_bind(owner, stamp);
    if (status == WILL_OK)
        owner->page_bytes = size;
    return status;
}

static grant_t *find(will_wdsm_owner_t *owner, const will_wdsm_token_t *token) {
    if (!token || !token->generation ||
        !same_stamp(&owner->stamp, &token->stamp))
        return NULL;
    for (size_t i = 0; i < WILL_WDSM_CERTIFICATES; ++i) {
        grant_t *grant = &owner->grants[i];
        const will_wdsm_token_t *current = &grant->token;
        if (current->generation == token->generation &&
            current->holder == token->holder &&
            current->holder_epoch == token->holder_epoch &&
            current->right == token->right &&
            current->range.offset == token->range.offset &&
            current->range.length == token->range.length)
            return grant;
    }
    return NULL;
}

static will_status_t validate(will_wdsm_owner_t *owner,
                              const will_wdsm_token_t *token,
                              will_node_id_t holder, will_epoch_t holder_epoch,
                              will_range_t range, will_wdsm_right_t right,
                              uint64_t now, grant_t **out) {
    if (!owner || !token || !valid_right(right) ||
        !will_range_valid(range, owner->page_bytes))
        return WILL_ERR_INVALID;
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    if (!holder || holder != token->holder ||
        holder_epoch != token->holder_epoch || !includes(token->range, range) ||
        (right == WILL_WDSM_WRITE && token->right != WILL_WDSM_WRITE))
        return WILL_ERR_REJECTED;
    grant_t *grant = find(owner, token);
    if (!grant || grant->revoking)
        return WILL_ERR_STALE;
    *out = grant;
    return WILL_OK;
}

will_status_t will_wdsm_grant(will_wdsm_owner_t *owner, will_node_id_t holder,
                              will_epoch_t holder_epoch, will_range_t range,
                              will_wdsm_right_t right, uint64_t now,
                              uint32_t duration, will_wdsm_token_t *out) {
    if (!owner || !out || !holder || !holder_epoch || !valid_right(right) ||
        !will_range_valid(range, owner->page_bytes) || !duration ||
        UINT64_MAX - now < duration)
        return WILL_ERR_INVALID;
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    grant_t *slot = NULL;
    for (size_t i = 0; i < WILL_WDSM_CERTIFICATES; ++i) {
        grant_t *candidate = &owner->grants[i];
        if (!candidate->token.generation) {
            if (!slot)
                slot = candidate;
        } else if (overlaps(candidate->token.range, range) &&
                   (candidate->revoking ||
                    candidate->token.right == WILL_WDSM_WRITE ||
                    right == WILL_WDSM_WRITE)) {
            return WILL_ERR_BUSY;
        }
    }
    if (!slot || owner->generation == UINT64_MAX)
        return WILL_ERR_NO_SPACE;
    *slot = (grant_t){
        .token =
            {
                .stamp = owner->stamp,
                .holder = holder,
                .holder_epoch = holder_epoch,
                .range = range,
                .right = right,
                .generation = ++owner->generation,
            },
        .deadline = now + duration,
    };
    *out = slot->token;
    return WILL_OK;
}

will_status_t will_wdsm_local_access(will_wdsm_owner_t *owner,
                                     will_range_t range,
                                     will_wdsm_right_t right, uint64_t now) {
    if (!owner || !valid_right(right) ||
        !will_range_valid(range, owner->page_bytes))
        return WILL_ERR_INVALID;
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    for (size_t i = 0; i < WILL_WDSM_CERTIFICATES; ++i) {
        const grant_t *grant = &owner->grants[i];
        if (grant->token.generation && overlaps(grant->token.range, range) &&
            (grant->revoking || grant->token.right == WILL_WDSM_WRITE ||
             right == WILL_WDSM_WRITE))
            return WILL_ERR_BUSY;
    }
    return WILL_OK;
}

will_status_t will_wdsm_state_at(will_wdsm_owner_t *owner, uint32_t offset,
                                 uint64_t now, will_wdsm_state_t *out) {
    if (!owner || !out || offset >= owner->page_bytes)
        return WILL_ERR_INVALID;
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    will_wdsm_state_t state = WILL_WDSM_H;
    for (size_t i = 0; i < WILL_WDSM_CERTIFICATES; ++i) {
        const grant_t *grant = &owner->grants[i];
        if (!grant->token.generation ||
            !includes(grant->token.range, (will_range_t){offset, 1}))
            continue;
        state = grant->revoking                         ? WILL_WDSM_T
                : grant->token.right == WILL_WDSM_WRITE ? WILL_WDSM_W
                                                        : WILL_WDSM_R;
        if (state != WILL_WDSM_R)
            break;
    }
    *out = state;
    return WILL_OK;
}

will_status_t will_wdsm_check(will_wdsm_owner_t *owner,
                              const will_wdsm_token_t *token,
                              will_node_id_t holder, will_epoch_t holder_epoch,
                              will_range_t range, will_wdsm_right_t right,
                              uint64_t now) {
    grant_t *grant;
    will_status_t status =
        validate(owner, token, holder, holder_epoch, range, right, now, &grant);
    if (status == WILL_OK && token->revision != grant->token.revision)
        return WILL_ERR_STALE;
    return status;
}

will_status_t will_wdsm_revoke(will_wdsm_owner_t *owner,
                               const will_wdsm_token_t *token, uint64_t now) {
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    grant_t *grant = find(owner, token);
    if (!grant)
        return WILL_ERR_STALE;
    grant->revoking = true;
    return WILL_OK;
}

will_status_t will_wdsm_release(will_wdsm_owner_t *owner,
                                const will_wdsm_token_t *token,
                                will_node_id_t holder,
                                will_epoch_t holder_epoch, uint64_t now) {
    will_status_t status = advance_clock(owner, now);
    if (status != WILL_OK)
        return status;
    if (!token || holder != token->holder ||
        holder_epoch != token->holder_epoch)
        return WILL_ERR_REJECTED;
    grant_t *grant = find(owner, token);
    if (!grant || grant->token.revision != token->revision)
        return WILL_ERR_STALE;
    *grant = (grant_t){0};
    return WILL_OK;
}

will_status_t will_wdsm_commit(will_wdsm_owner_t *owner,
                               const will_wdsm_token_t *token,
                               will_node_id_t holder, will_epoch_t holder_epoch,
                               will_range_t range, will_request_id_t request,
                               uint64_t now, will_wdsm_apply_t apply, void *ctx,
                               will_version_t *revision) {
    if (!apply || !revision || !request)
        return WILL_ERR_INVALID;
    grant_t *grant;
    will_status_t status = validate(owner, token, holder, holder_epoch, range,
                                    WILL_WDSM_WRITE, now, &grant);
    if (status != WILL_OK)
        return status;
    if (request == grant->last_request && token->revision == grant->last_base &&
        range.offset == grant->last_range.offset &&
        range.length == grant->last_range.length) {
        *revision = grant->token.revision;
        return WILL_OK;
    }
    if (token->revision != grant->token.revision ||
        request <= grant->last_request)
        return WILL_ERR_STALE;
    if (grant->token.revision == UINT32_MAX)
        return WILL_ERR_NO_SPACE;
    apply(ctx, range);
    grant->last_request = request;
    grant->last_range = range;
    grant->last_base = token->revision;
    *revision = ++grant->token.revision;
    return WILL_OK;
}
