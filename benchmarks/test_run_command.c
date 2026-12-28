/* Same byte-wise RUN parser used by app_main, no board or hardware access. */
#include "c61/main/run_command.h"
#include <assert.h>
#include <stdio.h>

static unsigned feed(bench_run_command_t *p, const char *s, char nonce[33]) {
    unsigned count = 0;
    for (; *s; ++s) {
        count += bench_run_feed(p, *s, nonce);
        assert(!bench_run_feed(p, -1, nonce)); // nonblocking USB input
    }
    return count;
}

int main(void) {
    bench_run_command_t p = {0};
    char nonce[33] = {0};
    assert(!feed(&p, "\nRUN\r\nRUN 0123\n", nonce));
    assert(!feed(&p, "RUN 0123456789abcdef0123456789abcdeF\n", nonce));
    assert(!feed(&p, "RUN 00000000000000000000000000000000\n", nonce));
    assert(!feed(&p, "RUN 0123456789abcdef0123456789abcdef extra\n", nonce));
    assert(!feed(&p, " RUN 0123456789abcdef0123456789abcdef\n", nonce));
    assert(!p.armed && !nonce[0]);
    assert(!feed(&p, "RUN 0123456789abcdef", nonce));
    assert(!feed(&p, "0123456789abcdef", nonce));
    assert(feed(&p, "\r\n", nonce) == 1);
    assert(p.armed && !strcmp(nonce, "0123456789abcdef0123456789abcdef"));
    assert(!feed(&p, "RUN ffffffffffffffffffffffffffffffff\n", nonce));
    assert(!strcmp(nonce, "0123456789abcdef0123456789abcdef"));
    puts("RUN parser PASS");
    return 0;
}
