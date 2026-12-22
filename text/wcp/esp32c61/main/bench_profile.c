#include "bench.h"
#if __has_include("wcp_local_profile.h")
#include "wcp_local_profile.h"
#endif
bool bench_profile(bench_profile_t *profile) {
#if __has_include("wcp_local_profile.h")
    *profile = local_bench;
    return true;
#else
    (void)profile;
    return false;
#endif
}
