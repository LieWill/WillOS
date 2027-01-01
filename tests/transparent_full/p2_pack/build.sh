#!/usr/bin/env bash
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$src/../../.." && pwd)
out=$(realpath -m "$1")
mkdir -p "$out"
cp "$src/entry.S" "$src/helper.S" "$src/manifest.json" "$out/"
for name in entry helper;do
  riscv32-esp-elf-gcc -c -Os -fno-pic -mno-relax -mabi=ilp32 -march=rv32imac_zicsr_zifencei -o "$out/$name.o" "$out/$name.S"
done
python3 "$repo/tools/willpack/pages.py" "$out/manifest.json" "$out" --page-size 16384 --footer-production
(cd "$out" && sha256sum --check trap.sha256)
