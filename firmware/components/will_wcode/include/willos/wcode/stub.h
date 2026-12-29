#pragma once
#include "willos/wcode/pages.h"

/* Worker/loader task only. Exclusively own space for the complete call.
 * Never mix this explicit mapper with a live trap/PMA mapper on its window.
 * body receives an exact immutable manifest entry after its declared closure
 * has been verified, mapped RX and pinned. No PC ever crosses the network. */
typedef will_status_t (*will_wcode_stub_body_t)(uintptr_t pc, void *ctx);
will_status_t will_wcode_stub_call(will_code_space_t *,
                                   const will_code_manifest_t *,
                                   const will_code_catalog_t *,
                                   uint32_t function, uint32_t version,
                                   const will_wcode_loader_config_t *,
                                   will_wcode_stub_body_t, void *);
bool will_wcode_uses_manifest(const will_code_space_t *,
                              const will_code_manifest_t *);
