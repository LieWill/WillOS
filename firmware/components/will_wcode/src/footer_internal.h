#pragma once
#include "willos/wcode/footer.h"

/* Single owned, internal page staging. source is the effective payload at
 * staging[0..byte_size). blank_scratch is a separate already-owned buffer,
 * used only for complete pre-program FF verification. REJECTED means no
 * mutation was attempted. All public footer_install checks remain separate. */
will_status_t will_wcode_footer_install_staged(const will_code_backend_t *,
    unsigned, const will_code_page_t *, uint8_t *staging,
    uint8_t *blank_scratch, unsigned blank_bytes);
