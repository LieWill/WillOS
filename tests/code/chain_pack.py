"""Produce a separate trusted test catalog with 15 non-tail-call RV32 frames."""
from pathlib import Path
import json
import subprocess
import sys

out = Path(sys.argv[1]).resolve()
out.mkdir(parents=True, exist_ok=False)
units = []
for n in range(1, 16):
    funcs = [{"id": n, "symbol": f"step{n}"}]
    code = f".text\n.globl step{n}\nstep{n}:\n"
    if n < 15:
        funcs[0]["depends"] = [{"id": n + 1, "version": 1}]
        code += f"""li t0,1
beq a0,t0,1f
addi sp,sp,-16
sw ra,12(sp)
addi a0,a0,-1
call step{n+1}
lw ra,12(sp)
addi sp,sp,16
addi a0,a0,1
1: ret
"""
    else:
        code += "li t0,2\nbeq a0,t0,bad\nret\n.balign 4\n.globl bad\nbad: .word 0\n"
        funcs.append({"id": 99, "symbol": "bad"})
    obj = f"step{n}.o"
    subprocess.run(["riscv32-esp-elf-gcc", "-c", "-mno-relax", "-mabi=ilp32",
                    "-march=rv32imac", "-x", "assembler", "-", "-o", obj],
                   input=code, text=True, check=True, cwd=out)
    units.append(dict(id=n, file=obj, provider=1, version=1, page=n-1, functions=funcs))
spec = out / "manifest.json"
spec.write_text(json.dumps(dict(abi=1, units=units)))
subprocess.run([sys.executable, "tools/willpack/pages.py", spec, out, "--page-size", "65536"], check=True)
with (out / "chain_images.c").open("w") as f:
    print('#include <stdint.h>', file=f)
    for n in range(1, 16):
        data = (out / f"page-{n}.bin").read_bytes()
        print(f"static const uint8_t p{n}[] = {{" + ",".join(map(str,data)) + "};", file=f)
    print("const uint8_t *const chain_images[] = {" +
          ",".join(f"p{i}" for i in range(1,16)) + "};", file=f)
