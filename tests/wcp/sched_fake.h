#ifndef WILLOS_TEST_SCHED_FAKE_H
#define WILLOS_TEST_SCHED_FAKE_H

#include "willos/sched/scheduler.h"

void sched_fake_finish_after_query(will_sched_t *);
void sched_fake_stack_limit(will_sched_t *, unsigned bytes);
void sched_fake_tick(will_sched_t *);
unsigned sched_fake_started(const will_sched_t *);

#endif
