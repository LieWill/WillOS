#!/usr/bin/env bash
# Dedicated scoped model; no devices, no Flash. The shared checkout is never
# edited by this script. The scratch snapshot is retained for inspection.
set -euo pipefail
source_root="$(cd "$(dirname "$0")/../../.." && pwd)"
scratch="$(mktemp -d -t will-hybrid-host.XXXXXX)"
mkdir "$scratch/src"
cp -a "$source_root/." "$scratch/src/"
cd "$scratch/src"
python3 - <<'PYTHON_RELEASE'
from pathlib import Path
p=Path("tests/wcp/test_wcp.c")
s=p.read_text()
a="int main(int argc, char **argv) {"
assert s.count(a)==1
s=s.replace(a,'#include "../transparent_pair/model/hybrid_runtime.inc"\n'+a,1)
a='    if (!strcmp(argv[1], "peer_guarded"))'
assert s.count(a)==1
s=s.replace(a,'    if (!strcmp(argv[1], "hybrid_fixture")) {test_hybrid_fixture();return 0;}\n'+a,1)
p.write_text(s)
PYTHON_RELEASE
cmake -S tests/wcp -B "$scratch/build" -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS=-DWILL_TEST_HYBRID_FIXTURE=1 -DWILL_TEST_NINE=OFF
cmake --build "$scratch/build" --target test_wcp -j 8
ulimit -c 0
ASAN_OPTIONS=detect_leaks=0 "$scratch/build/test_wcp" hybrid_fixture
printf 'Retained host-only test snapshot: %s\n' "$scratch"
