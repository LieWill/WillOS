#include "willos/sched/scheduler.h"
#include <assert.h>

int main(void) {
    will_sched_resources_t resources = {
        .observed_ms = 40,
        .free_ram = 16000,
        .largest_stack = 6000,
        .storage_free = 2000,
        .load_permille = 250,
        .free_slots = 1,
        .load_valid = true,
    };
    const will_sched_requirements_t need = {
        .stack_bytes = 4096,
        .extra_ram = 4096,
        .storage_bytes = 1000,
        .max_load_permille = 500,
    };
    assert(will_sched_admit(&resources, &need, 46, 6) == WILL_OK);
    assert(will_sched_admit(&resources, &need, 47, 6) == WILL_ERR_STALE);
    assert(will_sched_admit(&resources, &need, 39, 6) == WILL_ERR_STALE);
    will_sched_candidate_t candidates[] = {
        {5, true, resources}, {2, true, resources}, {3, false, resources}};
    candidates[2].resources.load_permille = 50;
    will_node_id_t selected;
    assert(will_sched_choose(candidates, 3, &need, 46, 6, &selected) ==
               WILL_OK &&
           selected == 2);
    uint64_t epochs[] = {11, 12, 13};
    will_sched_locality_hint_t hints[] = {
        {.id=5, .epoch=11, .view=2, .observed_ms=44, .compute_us=10000},
        {.id=2, .epoch=12, .view=2, .observed_ms=44, .code_us=600000},
        {.id=3, .epoch=13, .view=2, .observed_ms=44},
    };
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 3, &selected) == WILL_OK && selected == 5);
    hints[1].epoch++;
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 3, &selected) == WILL_OK && selected == 2);
    hints[1].epoch--;
    hints[1].observed_ms = 20;
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 3, &selected) == WILL_OK && selected == 2);
    hints[1].observed_ms = 44;
    /* Ambiguous or missing metadata must not short-circuit the resource
     * pass: a later admissible node can still be the resource-only winner. */
    hints[2] = hints[0];
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 3, &selected) == WILL_OK && selected == 2);
    hints[2].id = 3;
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 1, &selected) == WILL_OK && selected == 2);
    hints[0].movement_us = UINT64_MAX;
    assert(will_sched_choose_locality(candidates, 3, &need, 46, 6, epochs, 2,
        hints, 3, &selected) == WILL_OK && selected == 2);
    candidates[1].resources.load_valid = false;
    assert(will_sched_choose(candidates, 3, &need, 46, 6, &selected) ==
               WILL_OK &&
           selected == 5);
    candidates[0].resources.largest_stack = 1000;
    assert(will_sched_choose(candidates, 3, &need, 46, 6, &selected) ==
           WILL_ERR_NO_SPACE);
    candidates[0].online = candidates[1].online = false;
    assert(will_sched_choose(candidates, 3, &need, 46, 6, &selected) ==
           WILL_ERR_OFFLINE);
}
