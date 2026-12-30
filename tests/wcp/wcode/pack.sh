#!/bin/bash
set -eu
out=${1:?output directory}
mkdir -p "$out"
cp tests/wcp/wcode/manifest.json "$out/"
for x in entry helper; do
  riscv32-esp-elf-gcc -c -Os -fno-pic -mno-relax -mabi=ilp32 -march=rv32imac_zicsr_zifencei -o "$out/$x.o" tests/wcp/wcode/$x.c
done
python3 tools/willpack/pages.py "$out/manifest.json" "$out" --page-size 65536
gcc -Ifirmware/components/will_wcode/include -Ifirmware/components/will_common/include -fsyntax-only "$out/pages.c"
cat "$out/layout.json"
