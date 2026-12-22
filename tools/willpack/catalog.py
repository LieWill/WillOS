#!/usr/bin/env python3
"""Generate an immutable WillOS code catalog from an explicit ELF manifest."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


def uint(value, bits, *, minimum=1):
    value = int(value, 0) if isinstance(value, str) else value
    if type(value) is not int or not minimum <= value < 1 << bits:
        raise ValueError(f"invalid {bits}-bit integer {value!r}")
    return value


def symbols(nm, path, selection):
    output = subprocess.run(
        [nm, "-P", "-g", selection, str(path)],
        check=True, text=True, capture_output=True,
    ).stdout
    return dict((row[0], row[1]) for line in output.splitlines()
                if len(row := line.split()) >= 2)


def load_manifest(path, nm):
    spec = json.loads(path.read_text(encoding="utf-8"))
    units, functions = {}, {}
    abi = uint(spec["abi"], 16)
    build = bytes.fromhex(spec["build_id"])
    if len(build) != 16 or not any(build):
        raise ValueError("build_id needs 16 nonzero-or-zero hex bytes and cannot be all zero")
    for record in spec["units"]:
        uid = uint(record["id"], 32)
        if uid in units:
            raise ValueError(f"duplicate unit {uid}")
        obj = path.parent / record["file"]
        data = obj.read_bytes()
        if not data.startswith(b"\x7fELF"):
            raise ValueError(f"{obj} is not ELF")
        address = uint(record["address"], 64, minimum=0)
        size = uint(len(data), 32)
        if address + size > 1 << 64:
            raise ValueError(f"unit {uid} overflows its address")
        if any(address < u["address"] + u["size"] and u["address"] < address + size
               for u in units.values()):
            raise ValueError(f"unit {uid} overlaps a logical code range")
        exports = symbols(nm, obj, "--defined-only")
        units[uid] = dict(id=uid, provider=uint(record["provider"], 8), abi=abi,
                          version=uint(record["version"], 32), address=address, size=size,
                          digest=hashlib.sha256(data).digest(), build=build,
                          imports=symbols(nm, obj, "--undefined-only"))
        if units[uid]["provider"] > 8:
            raise ValueError(f"unit {uid} provider is outside the node roster")
        for function in record["functions"]:
            fid, name = uint(function["id"], 32), function["symbol"]
            if fid in functions:
                raise ValueError(f"duplicate function {fid}")
            if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) or exports.get(name) not in ("T", "W"):
                raise ValueError(f"function {fid} does not identify an exported text symbol in {obj}")
            deps = [(uint(dep["id"], 32), uint(dep["version"], 32))
                    for dep in function.get("depends", [])]
            if len(deps) > 64:
                raise ValueError(f"function {fid} exceeds the dependency limit")
            functions[fid] = (uid, name, deps)
    if not 1 <= len(units) <= 32 or not 1 <= len(functions) <= 64:
        raise ValueError("catalog exceeds the supported size or is empty")

    edges = {uid: set() for uid in units}
    declared = {uid: set() for uid in units}
    for fid, (uid, _, deps) in functions.items():
        for dep, version in deps:
            if dep not in functions:
                raise ValueError(f"function {fid} references missing function {dep}")
            other, symbol, _ = functions[dep]
            if units[other]["version"] != version:
                raise ValueError(f"version conflict on dependency {dep}")
            if other != uid:
                edges[uid].add(other)
                declared[uid].add(symbol)
    for uid, unit in units.items():
        missing = unit["imports"].keys() - declared[uid]
        if missing:
            raise ValueError(f"unit {uid} contains undeclared imports {sorted(missing)}")

    active, done = set(), set()

    def visit(uid):
        if uid in active:
            raise ValueError(f"cyclic dependency at unit {uid}")
        if uid not in done:
            active.add(uid)
            for dep in sorted(edges[uid]):
                visit(dep)
            active.remove(uid)
            done.add(uid)

    for uid in sorted(units):
        visit(uid)
    return units, functions


def c_bytes(value):
    return "{" + ", ".join(f"0x{byte:02x}" for byte in value) + "}"


def generate(units, functions):
    lines = ['#include "willos/wcode/catalog.h"', ""]
    for fid, (_, _, deps) in sorted(functions.items()):
        if deps:
            lines.append(f"static const will_code_dependency_t dependencies_{fid}[] = {{")
            lines.extend(f"    {{{dep}u, {version}u}}," for dep, version in deps)
            lines.extend(["};", ""])
    lines.append("static const will_code_unit_t units[] = {")
    for _, unit in sorted(units.items()):
        lines.extend([
            "    {",
            f'        .id = {unit["id"]}u, .provider = {unit["provider"]}, .abi = {unit["abi"]},',
            f'        .version = {unit["version"]}u, .logical_address = UINT64_C({unit["address"]}),',
            f'        .byte_size = {unit["size"]}u,',
            f'        .build_id = {c_bytes(unit["build"])},',
            f'        .sha256 = {c_bytes(unit["digest"])},',
            "    },",
        ])
    lines.extend(["};", "", "static const will_code_function_t functions[] = {"])
    for fid, (uid, name, deps) in sorted(functions.items()):
        fields = f', .dependencies = dependencies_{fid}, .dependency_count = {len(deps)}' if deps else ""
        lines.append(f'    {{.id = {fid}u, .unit = {uid}u, .symbol = "{name}"{fields}}},')
    lines.extend([
        "};", "", "const will_code_catalog_t will_generated_catalog = {",
        f"    .units = units, .functions = functions, .unit_count = {len(units)},",
        f"    .function_count = {len(functions)},", "};", "",
    ])
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--nm", default="riscv32-esp-elf-nm")
    args = parser.parse_args()
    try:
        units, functions = load_manifest(args.manifest, args.nm)
        args.output.write_text(generate(units, functions), encoding="utf-8")
    except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError) as err:
        print(f"willpack: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
