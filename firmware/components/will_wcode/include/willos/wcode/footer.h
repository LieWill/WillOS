#pragma once
#include "willos/wcode/pages.h"

/* Experimental 16 KiB self-describing NOR slot. It is deliberately NOT
 * selected by the production cache. Caller owns slot allocation and pins:
 * install only into an erased, unmapped, unreferenced slot. A failed install
 * must be quarantined until readback/reopen, never automatically erased. */
enum { WILL_FOOTER_PAGE=16384, WILL_FOOTER_OFFSET=16256,
       WILL_FOOTER_LIMIT=16252, WILL_FOOTER_SIZE=128 };
/* Scratch must be separate from payload and at least WILL_FOOTER_PAGE bytes.
 * io is raw, unencrypted NOR storage; addr is a physical slot-relative
 * offset into that backend and must be page aligned. No erase is performed.
 * The manifest page digest retains zero-padded 16 KiB semantics. */
will_status_t will_wcode_footer_install(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *page,const void *payload,uint8_t *scratch);
/* Revalidate a known committed slot against the trusted page identity and
 * actual executable prefix, including physical zero padding and guard. */
will_status_t will_wcode_footer_verify(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *page,uint8_t *scratch);

/* Validate an already read complete physical slot, with no I/O or mutation.
 * Format 3 additionally binds unit id/version/provider and build id. The
 * executable SHA remains the canonical zero-padded 16 KiB SHA. */
will_status_t will_wcode_footer_validate_image(const will_code_page_t *,
                                               const uint8_t *slot);
/* Verify a complete durably retired slot: exact trusted bytes/metadata/CRC,
 * with all-zero retirement marker. A torn erase is not automatically free. */
will_status_t will_wcode_footer_validate_retired_image(const will_code_page_t *,
                                                        const uint8_t *slot);
enum { WILL_FOOTER_COMMIT_AT=WILL_FOOTER_OFFSET+124 };
