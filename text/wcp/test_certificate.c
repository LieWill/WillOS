#include "willos/wdsm/certificate.h"
#include <assert.h>
#include <string.h>

typedef struct {
    unsigned calls;
    uint8_t page[64];
    uint8_t value;
} backing_t;

static void apply(void *ctx, will_range_t range) {
    backing_t *backing = ctx;
    ++backing->calls;
    memset(backing->page + range.offset, backing->value, range.length);
}

int main(void) {
    will_wdsm_owner_t *owner = will_wdsm_owner_create(64);
    assert(owner);
    will_wdsm_token_t a, b, c, d;
    const will_range_t left = {0, 32}, right = {32, 32}, crossing = {31, 2};
    assert(will_wdsm_grant(owner, 1, 9, left, WILL_WDSM_WRITE, 0, 60, &a) ==
           WILL_ERR_OFFLINE);
    will_wdsm_stamp_t stamp = {
        .physical_owner = 2,
        .page = 3,
        .master_epoch = 8,
        .owner_epoch = 8,
        .view = 1,
        .allocation = 1,
    };
    assert(will_wdsm_bind(owner, &stamp) == WILL_OK);
    will_wdsm_state_t state;
    assert(will_wdsm_state_at(owner, 31, 0, &state) == WILL_OK &&
           state == WILL_WDSM_H);
    assert(will_wdsm_grant(owner, 1, 9, left, WILL_WDSM_WRITE, 1, 60, &a) ==
           WILL_OK);
    assert(will_wdsm_grant(owner, 3, 7, crossing, WILL_WDSM_WRITE, 1, 60, &d) ==
           WILL_ERR_BUSY);
    assert(will_wdsm_grant(owner, 3, 7, right, WILL_WDSM_WRITE, 1, 60, &b) ==
           WILL_OK);
    assert(will_wdsm_state_at(owner, 31, 1, &state) == WILL_OK &&
           state == WILL_WDSM_W);
    assert(will_wdsm_local_access(owner, right, WILL_WDSM_READ, 1) ==
           WILL_ERR_BUSY);
    assert(will_wdsm_check(owner, &a, 2, 9, left, WILL_WDSM_WRITE, 1) ==
           WILL_ERR_REJECTED);
    assert(will_wdsm_check(owner, &a, 1, 10, left, WILL_WDSM_WRITE, 1) ==
           WILL_ERR_REJECTED);
    assert(will_wdsm_check(owner, &a, 1, 9, crossing, WILL_WDSM_WRITE, 1) ==
           WILL_ERR_REJECTED);
    backing_t backing = {.value = 42};
    will_version_t revision;
    assert(will_wdsm_commit(owner, &a, 1, 9, left, 1, 2, apply, &backing,
                            &revision) == WILL_OK);
    assert(revision == 1 && backing.calls == 1);
    backing.value = 99;
    assert(will_wdsm_commit(owner, &a, 1, 9, left, 1, 3, apply, &backing,
                            &revision) == WILL_OK);
    assert(revision == 1 && backing.calls == 1);
    assert(will_wdsm_commit(owner, &a, 1, 9, left, 2, 4, apply, &backing,
                            &revision) == WILL_ERR_STALE);
    assert(will_wdsm_commit(owner, &b, 3, 7, right, 1, 4, apply, &backing,
                            &revision) == WILL_OK);
    assert(revision == 1 && backing.calls == 2);
    for (size_t i = 0; i < sizeof(backing.page); ++i)
        assert(backing.page[i] == (i < 32 ? 42 : 99));
    assert(will_wdsm_revoke(owner, &a, 5) == WILL_OK);
    assert(will_wdsm_state_at(owner, 0, 5, &state) == WILL_OK &&
           state == WILL_WDSM_T);
    a.revision = revision;
    assert(will_wdsm_commit(owner, &a, 1, 9, left, 2, 5, apply, &backing,
                            &revision) == WILL_ERR_STALE);
    assert(will_wdsm_release(owner, &a, 1, 9, 5) == WILL_OK);
    assert(will_wdsm_state_at(owner, 0, 5, &state) == WILL_OK &&
           state == WILL_WDSM_H);
    assert(will_wdsm_grant(owner, 1, 9, left, WILL_WDSM_READ, 5, 10, &a) ==
           WILL_OK);
    assert(will_wdsm_grant(owner, 3, 7, left, WILL_WDSM_READ, 5, 10, &c) ==
           WILL_OK);
    assert(will_wdsm_state_at(owner, 0, 5, &state) == WILL_OK &&
           state == WILL_WDSM_R);
    assert(will_wdsm_local_access(owner, left, WILL_WDSM_READ, 5) == WILL_OK);
    assert(will_wdsm_local_access(owner, left, WILL_WDSM_WRITE, 5) ==
           WILL_ERR_BUSY);
    assert(will_wdsm_check(owner, &c, 3, 7, left, WILL_WDSM_READ, 15) ==
           WILL_ERR_STALE);
    assert(will_wdsm_grant(owner, 3, 7, left, WILL_WDSM_WRITE, 15, 15, &d) ==
           WILL_OK);
    assert(d.generation > c.generation);
    ++stamp.view;
    assert(will_wdsm_bind(owner, &stamp) == WILL_OK);
    assert(will_wdsm_commit(owner, &d, 3, 7, left, 1, 16, apply, &backing,
                            &revision) == WILL_ERR_STALE);
    assert(will_wdsm_bind(owner, NULL) == WILL_OK);
    assert(will_wdsm_local_access(owner, left, WILL_WDSM_READ, 16) ==
           WILL_ERR_OFFLINE);
    assert(will_wdsm_bind(owner, &stamp) == WILL_OK);
    assert(will_wdsm_grant(owner, 1, 9, left, WILL_WDSM_WRITE, 16, 15, &a) ==
           WILL_OK);
    assert(a.generation > d.generation);
    assert(!will_range_valid((will_range_t){UINT32_MAX, 2}, UINT32_MAX));
    will_wdsm_owner_destroy(owner);
}
