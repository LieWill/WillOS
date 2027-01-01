#pragma once
#include "willos/wcode/pages.h"

/* Shared by configured hardware start and host contract tests. An explicitly
 * declared wrapper is authenticated *before* attempting a backend; only the
 * two known compatibility conditions may select the legacy index. */
typedef will_status_t (*will_code_opener_t)(const will_code_manifest_t *,
                                            const will_wcode_loader_config_t *);
typedef enum {
    WILL_CODE_CHOICE_NONE, WILL_CODE_CHOICE_FOOTER, WILL_CODE_CHOICE_LEGACY,
    WILL_CODE_CHOICE_MISSING, WILL_CODE_CHOICE_OLD_INDEX
} will_code_choice_t;
static inline will_status_t will_wcode_choose_loader(
    const will_code_manifest_t *m,const will_wcode_loader_config_t *c,
    will_code_opener_t footer,will_code_opener_t index,will_code_choice_t *choice) {
    *choice=WILL_CODE_CHOICE_NONE;
    if(!c||!index)return WILL_ERR_INVALID;
    if(!footer||!c->footer_manifest) {
        *choice=WILL_CODE_CHOICE_LEGACY;
        return index(m,c);
    }
    if(c->footer_manifest->manifest!=m||
       !will_wcode_footer_manifest_valid(c->footer_manifest))return WILL_ERR_INVALID;
    if(!c->pull&&!c->whole_pull&&(c->async_pull.begin||c->async_pull.finish))
        return WILL_ERR_UNSUPPORTED;
    will_status_t rc=footer(m,c);
    if(rc==WILL_OK){*choice=WILL_CODE_CHOICE_FOOTER;return rc;}
    if(rc!=WILL_ERR_NOT_FOUND&&rc!=WILL_ERR_STALE)return rc;
    *choice=rc==WILL_ERR_NOT_FOUND?WILL_CODE_CHOICE_MISSING:WILL_CODE_CHOICE_OLD_INDEX;
    return index(m,c);
}
