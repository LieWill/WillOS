#ifndef WILLOS_RUNTIME_PROBE_H
#define WILLOS_RUNTIME_PROBE_H

#include "bench.h"

/* Run on the benchmark's service task. The profile uses a secure mesh. */
void bench_runtime(const bench_profile_t *);

#endif
