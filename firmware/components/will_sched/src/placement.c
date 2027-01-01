#include "willos/sched/scheduler.h"

static bool valid(const will_sched_requirements_t *need) {
    return need && need->stack_bytes >= WILL_SCHED_MIN_STACK &&
           need->max_load_permille <= 1000;
}

will_status_t will_sched_admit(const will_sched_resources_t *have,
                               const will_sched_requirements_t *need,
                               uint64_t now, uint64_t max_age) {
    if (!have || !valid(need))
        return WILL_ERR_INVALID;
    if (have->observed_ms > now || now - have->observed_ms > max_age)
        return WILL_ERR_STALE;
    if (!have->free_slots || have->largest_stack < need->stack_bytes ||
        have->free_ram < need->stack_bytes ||
        have->free_ram - need->stack_bytes < need->extra_ram ||
        have->storage_free < need->storage_bytes)
        return WILL_ERR_NO_SPACE;
    if (need->max_load_permille <
        (have->load_valid ? have->load_permille : 1000))
        return WILL_ERR_BUSY;
    return WILL_OK;
}

static bool better(const will_sched_candidate_t *candidate,
                   const will_sched_candidate_t *best) {
    const will_sched_resources_t *a = &candidate->resources,
                                 *b = &best->resources;
    const uint16_t a_load = a->load_valid ? a->load_permille : 1000;
    const uint16_t b_load = b->load_valid ? b->load_permille : 1000;
    if (a_load != b_load)
        return a_load < b_load;
    if (a->free_ram != b->free_ram)
        return a->free_ram > b->free_ram;
    return candidate->id < best->id;
}

static uint64_t add_cost(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

/* One admission pass serves both policies. If any eligible candidate's cost
 * is unknown or ambiguous, retain the deterministic resource-only result. */
will_status_t will_sched_choose_locality(const will_sched_candidate_t *candidates,
    unsigned count, const will_sched_requirements_t *need, uint64_t now,
    uint64_t max_age, const uint64_t *epochs, uint32_t view,
    const will_sched_locality_hint_t *hints, unsigned hint_count, will_node_id_t *out) {
    if (!candidates || !count || !out || !valid(need))
        return WILL_ERR_INVALID;
    const will_sched_candidate_t *best = 0, *local_best = 0;
    uint64_t best_cost = 0;
    bool online = false, locality = epochs && view && hints && hint_count;
    for (unsigned i = 0; i < count; ++i) {
        const will_sched_candidate_t *c = &candidates[i];
        if (!c->id || !c->online)
            continue;
        online = true;
        if (will_sched_admit(&c->resources, need, now, max_age) != WILL_OK)
            continue;
        if (!best || better(c, best))
            best = c;
        if (!locality)
            continue;
        const will_sched_locality_hint_t *h = 0;
        for (unsigned j = 0; j < hint_count; ++j) {
            if (hints[j].id != c->id)
                continue;
            if (h) { h = 0; break; }
            h = &hints[j];
        }
        if (!h || !epochs[i] || h->epoch != epochs[i] || h->view != view ||
            h->observed_ms > now || now - h->observed_ms > max_age) {
            locality = false;
            continue;
        }
        uint64_t cost = add_cost(add_cost(h->compute_us, h->movement_us), h->code_us);
        if (!local_best || cost < best_cost ||
            (cost == best_cost && better(c, local_best))) {
            local_best = c;
            best_cost = cost;
        }
    }
    if (!best)
        return online ? WILL_ERR_NO_SPACE : WILL_ERR_OFFLINE;
    *out = (locality && local_best ? local_best : best)->id;
    return WILL_OK;
}

will_status_t will_sched_choose(const will_sched_candidate_t *candidates,
                                unsigned count,
                                const will_sched_requirements_t *need,
                                uint64_t now, uint64_t max_age,
                                will_node_id_t *out) {
    return will_sched_choose_locality(candidates, count, need, now, max_age,
                                     0, 0, 0, 0, out);
}
