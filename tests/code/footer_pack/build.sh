#!/usr/bin/env bash
set -euo pipefail
if [ "$#" -ne 1 ]; then
  printf 'usage: %s NEW_OUTPUT_DIRECTORY\n' "$0" >&2
  exit 2
fi
src=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$src/../../.." && pwd)
out=$(realpath -m "$1")
if [ -e "$out" ]; then
  printf 'Refusing an existing output directory: %s\n' "$out" >&2
  exit 2
fi
mkdir -p "$out"
cp "$src/"*.S "$src/manifest.json" "$out/"
for name in entry helper third fourth fifth; do
  riscv32-esp-elf-gcc -c -Os -fno-pic -mno-relax -mabi=ilp32 \
    -march=rv32imac_zicsr_zifencei -o "$out/$name.o" "$out/$name.S"
done
python3 "$repo/tools/willpack/pages.py" "$out/manifest.json" "$out" \
  --page-size 16384 --footer
(cd "$out" && sha256sum --check trap.sha256)
python3 - "$out" <<'PY'
from pathlib import Path
import sys
root=Path(sys.argv[1])
names=sorted(p.name for p in root.glob('page-*.bin'))
assert names==[f'page-{i}.bin' for i in range(1,6)]
for name in names:
    data=root.joinpath(name).read_bytes()
    assert len(data)==16252, name
print('Verified five trusted Footer payloads: 16252 bytes each')
PY
