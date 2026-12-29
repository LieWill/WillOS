#include "willos/wcode/stub.h"

will_status_t will_wcode_stub_call(will_code_space_t *s,
                                   const will_code_manifest_t *m,
                                   const will_code_catalog_t *catalog,
                                   uint32_t id, uint32_t version,
                                   const will_wcode_loader_config_t *loader,
                                   will_wcode_stub_body_t invoke, void *ctx) {
    uintptr_t pc;
    if (!will_wcode_uses_manifest(s, m) || !loader || !invoke || !catalog)
        return WILL_ERR_INVALID;
    will_status_t rc = will_wcode_resolve(m, id, version, &pc);
    if (rc != WILL_OK)
        return rc;
    const will_code_page_t *entry = will_wcode_lookup(m, pc);
    const will_code_function_t *fn = will_wcode_function(catalog, id);
    if (!fn || !entry || fn->unit != entry->unit.id)
        return WILL_ERR_STALE;
    const will_code_unit_t *deps[WILL_WCODE_MAX_UNITS];
    size_t n = 0, pinned = 0;
    rc = will_wcode_closure(catalog, id, entry->unit.version, entry->unit.abi,
                            deps, WILL_WCODE_MAX_UNITS, &n);
    if (rc)
        return rc;
    uintptr_t va[WILL_WCODE_MAX_UNITS];
    for (size_t i = 0; i < n; ++i) {
        const will_code_page_t *p = NULL;
        for (unsigned j = 0; j < m->count; ++j)
            if (m->pages[j].unit.id == deps[i]->id) {
                p = &m->pages[j];
                break;
            }
        if (!p || p->unit.version != deps[i]->version ||
            p->unit.abi != deps[i]->abi ||
            p->unit.provider != deps[i]->provider)
            return WILL_ERR_STALE;
        va[i] = (uintptr_t)p->unit.logical_address;
    }
    for (; pinned < n; ++pinned) {
        rc = will_wcode_acquire_lazy(s, va[pinned], loader);
        if (rc != WILL_OK)
            break;
    }
    if (rc == WILL_OK)
        rc = invoke(pc, ctx);
    while (pinned)
        if (will_wcode_release_page(s, va[--pinned]) != WILL_OK)
            rc = WILL_ERR_IO;
    return rc; /* a started user function is never re-entered on failure */
}
