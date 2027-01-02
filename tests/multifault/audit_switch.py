"""Inspect the linked ESP32-C61 scheduler hook, not just source attributes.

Checks all direct branches/tails/calls, AUIPC/JALR resolved targets and annotated
address relocations in the new hook's reachable executable closure. The ESP-IDF
scheduler's pre-existing overflow/assert failure paths are explicitly excluded
from the normal path (they terminate), as is the project's abort-to-panic path.
Dynamic data targets still require source/lifetime audit: an internal pointer
variable alone does not imply its target is internal.
"""
import argparse
from collections import deque
from dataclasses import dataclass
import re
import subprocess

ADDR = re.compile(r"\b([0-9a-f]{8}) <([^>]+)>")
HEAD = re.compile(r"^([0-9a-f]{8}) <([^>]+)>:$")
INST = re.compile(r"^\s*([0-9a-f]{8}):\s+([a-z][a-z0-9.]*)(?:\s+(.*))?$")
# Known ROM builtin in this SDK's ordinary scheduler.
ROM = {"__clzsi2", "systimer_hal_get_counter_value"}
SDK_TERMINAL = {"vApplicationStackOverflowHook", "__assert_func"}
TERMINAL = {"abort"}

@dataclass
class Function:
    address: int
    name: str
    section: str
    code: list

def inspect(elf,objdump):
    text=subprocess.check_output([objdump,"-d","--no-show-raw-insn",elf],text=True)
    functions={}; current=None;section=None
    for line in text.splitlines():
        if line.startswith("Disassembly of section "):
            section=line.removeprefix("Disassembly of section ").removesuffix(":");current=None
        h=HEAD.match(line)
        if h:
            current=Function(int(h[1],16),h[2],section,[])
            functions[current.address]=current
        elif current and (i:=INST.match(line)):
            current.code.append((int(i[1],16),i[2],i[3] or ""))
    roots=[f for f in functions.values() if f.name=="__wrap_vTaskSwitchContext"]
    assert len(roots)==1, roots
    root=roots[0]
    calls=[];bad=[];fatal=[];done=set();todo=deque([root])
    # Audit actual callers of the linked hook. Wrapper symbol without a branch
    # from the port dispatch is insufficient.
    callers=[]
    for f in functions.values():
        for ins,op,args in f.code:
            if op not in ("jal","j","jalr","jr"):continue
            matches=ADDR.findall(args)
            if any(int(address,16)==root.address for address,name in matches):
                callers.append((f.name,hex(ins)))
    if not callers:bad.append("no linked caller of __wrap_vTaskSwitchContext")
    def follow(f,ins,op,address,name):
        a=int(address,16); symbol=name.split("+0x")[0]
        # f's own local labels never need another walk.
        if f.address<=a<=(f.code[-1][0] if f.code else f.address):return
        if symbol in TERMINAL or (f.name=="vTaskSwitchContext" and symbol in SDK_TERMINAL):
            fatal.append((f.name,hex(ins),symbol,hex(a)))
            if symbol in TERMINAL and not (0x40800000<=a<0x40900000):
                bad.append(f"new fatal boundary itself is not IRAM: {f.name} {hex(ins)} -> {symbol} {hex(a)}")
            return
        if symbol in ROM and 0x40000000<=a<0x40040000:
            calls.append((f.name,hex(ins),symbol,hex(a),"ROM"));return
        if a not in functions:
            bad.append(f"unresolved nonlocal control edge {f.name} {hex(ins)} {op} -> {name} {hex(a)}");return
        target=functions[a]
        calls.append((f.name,hex(ins),target.name,hex(a),target.section))
        todo.append(target)
    # SDK ESP timer uses a single HAL conversion callback. Verify the linked
    # C61 early initializer loads the internal conversion function, stores
    # it in the ops passed to the ROM setter for the same DRAM context, and
    # that the clock reads that context's callback. Unknown images fail closed.
    timer = next((f for f in functions.values() if f.name=="esp_timer_get_time"),None)
    ticks = next((f for f in functions.values() if f.name=="systimer_ticks_to_us"),None)
    init = next((f for f in functions.values() if f.name=="esp_timer_impl_early_init"),None)
    symbols=subprocess.check_output([objdump,"-t",elf],text=True)
    hal=re.search(r"(?m)^([0-9a-f]{8})\s+l\s+O\s+\.dram[^\s]*\s+[0-9a-f]+\s+systimer_hal$",symbols)
    def clock_indirect_ok(f,op,args):
        if f is not timer or op!="jalr" or args.strip()!="s0" or not ticks or not init or not hal:
            return False
        clock=[(m,a.split("#")[0].strip()) for _,m,a in f.code]
        indirect=clock.index(("jalr","s0"))
        same_hal=any("<systimer_hal>" in a for _,_,a in f.code)
        clock_shape=indirect>0 and any(m=="lw" and a=="s0,4(a0)" for m,a in clock[:indirect])
        counter=any("<systimer_hal_get_counter_value>" in a for _,_,a in f.code[:indirect])
        iargs=[a for _,_,a in init.code]
        def position(symbol):
            return next((i for i,a in enumerate(iargs) if "<"+symbol+">" in a),-1)
        t, h, setter=map(position,("systimer_ticks_to_us","systimer_hal","systimer_hal_set_tick_rate_ops"))
        initializer=0<=t<h<setter and any(m=="sw" and a.strip()=="a5,8(sp)" for _,m,a in init.code[t+1:h]) and any(m=="addi" and a.strip()=="a1,sp,8" for _,m,a in init.code[h:setter])
        proof=same_hal and clock_shape and counter and initializer and ticks.section.startswith(".iram") and 0x40800000<=int(hal[1],16)<0x40900000
        if proof:
            calls.append((f.name,"indirect HAL callback",ticks.name,hex(ticks.address),ticks.section))
            todo.append(ticks)
            print("VERIFIED ESP timer indirect callback via",init.name,"DRAM",hal[1])
        return proof
    while todo:
        f=todo.popleft()
        if f.address in done:continue
        done.add(f.address)
        if not f.section.startswith(".iram"):
            bad.append(f"non-IRAM executable target: {f.name} {hex(f.address)} {f.section}")
            continue
        for ins,op,args in f.code:
            matches=ADDR.findall(args)
            transfer=op in ("jal","j","jalr","jr","tail","call") or op.startswith("b")
            if transfer:
                if not matches:
                    if clock_indirect_ok(f,op,args):continue
                    # Return has a separate RET instruction; every actual
                    # indirect edge lacking resolved target needs manual review.
                    bad.append(f"unresolved transfer {f.name} {hex(ins)} {op} {args}")
                    continue
                follow(f,ins,op,*matches[-1]);continue
            # The original SDK scheduler has assertion text references on its
            # fatal-only branch. It has not been modified by this wrapper.
            for addr,name in matches:
                a=int(addr,16)
                if 0x42000000<=a<0x43000000 and f.name!="vTaskSwitchContext":
                    bad.append(f"Flash/PSRAM-window address reference {f.name} {hex(ins)} {op} {name} {hex(a)}")
    for a in sorted(done):
        f=functions[a];print(f"{f.section:12} {a:08x} {f.name}")
    for name,ins in callers:print(f"LINKED CALLER {name} {ins}")
    for edge in calls:print("EDGE",*edge)
    for edge in fatal:print("TERMINAL",*edge)
    for err in bad:print("FAIL",err)
    if bad:return 1
    print("PASS normal static hook closure; dynamic object target lifetime reviewed separately")
    return 0

if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("elf")
    p.add_argument("--objdump",default="riscv32-esp-elf-objdump")
    a=p.parse_args()
    raise SystemExit(inspect(a.elf,a.objdump))
