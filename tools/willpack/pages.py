"""Link named RV32 groups into deterministic, immutable XIP pages."""
import argparse
import hashlib
import struct
import json
from pathlib import Path
import subprocess
import tempfile

BASE, PAGE = 0x42780000, 16384


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def build(source, dest, prefix, page_size=16384, provider_c=None, footer=False, footer_production=False):
    require(page_size in (16384, 65536), "unsupported MMU page size")
    footer = footer or footer_production
    require(not footer or page_size == 16384, "Footer only supports 16KiB hardware pages")
    BASE, PAGE = (0x42780000, 16384) if page_size == 16384 else (0x43E00000, 65536)
    dest.mkdir(parents=True, exist_ok=True)
    lock = dest / "layout.json"
    # Never accept stale output after a failed incremental repack.
    marker = dest / "trap.sha256"
    marker.unlink(missing_ok=True)
    spec = json.loads(source.read_text())
    old = json.loads(lock.read_text()) if lock.exists() else {"groups": {}, "entries": {}}
    if old.get("groups") and (old.get("page_size",65536)!=PAGE or
                              old.get("base",0x43E00000)!=BASE):
        raise ValueError("existing pack layout uses a different hardware page geometry; use a new output directory")
    groups = {}
    exports = {}
    slots = {}
    with tempfile.TemporaryDirectory(dir=dest) as tmp:
        stage = Path(tmp).resolve()
        def tool(name, *args):
            return subprocess.check_output([prefix + name, *args], cwd=tmp, text=True)

        for i, g in enumerate(spec["units"]):
            uid = str(g["id"])
            require(uid not in groups and 1 <= g["provider"] <= 8, uid)
            obj = f"g{i}.o"
            Path(tmp, obj).write_bytes((source.parent / g["file"]).read_bytes())
            header = tool("readelf", "-h", obj)
            require("RISC-V" in header and "ELF32" in header and "little endian" in header
                    and "REL (Relocatable file)" in header and "soft-float ABI" in header, obj)
            size = 0
            for line in tool("size", "-A", obj).splitlines():
                fields = line.split()
                if fields and fields[0].startswith((".text", ".rodata", ".srodata")):
                    size += int(fields[1]) + 3
            require(0 < size <= PAGE, obj)
            names = {l.split()[0] for l in tool("nm", "-Pg", "--defined-only", obj).splitlines()
                     if l.split()[1] == "T"}
            for f in g["functions"]:
                key = str(f["id"])
                require(key not in exports and f["symbol"] in names and 0 < f["id"] < 2**32, key)
                exports[key] = (uid, f["symbol"], g["version"])
            groups[uid] = (g, obj, size)
        require(0 < len(exports) <= 64 and spec["abi"] == 1, "ABI or function count")
        for uid in sorted(groups, key=lambda k: (k not in old["groups"] and "page" not in groups[k][0],
                                                 -groups[k][2], k)):
            g, obj, size = groups[uid]
            page = g.get("page", old["groups"].get(uid))
            for n in range(32) if page is None else [page]:
                require(0 <= n < 32, "invalid page")
                slot = slots.setdefault(n, [])
                if (not slot or groups[slot[0]][0]["provider"] == g["provider"]) and sum(
                        groups[u][2] for u in slot) + size <= PAGE:
                    slot.append(uid)
                    break
            else:
                raise ValueError("group overflow/provider mismatch " + uid)
        for uid, (group, obj, _) in groups.items():
            allowed = set()
            for export in group["functions"]:
                for dep in export.get("depends", []):
                    target = exports.get(str(dep["id"]))
                    require(target and target[2] == dep["version"], "missing export or version conflict")
                    allowed.add(target[1])
            imports = {line.split()[0] for line in tool("nm", "-Pg", "--undefined-only", obj).splitlines()}
            require(imports <= allowed, "undeclared imports " + str(imports - allowed))
        pages = {u: n for n, members in slots.items() for u in members}
        # The zero page traps instruction fetches only. Permit cross-page
        # imports solely as zero-addend transfers to declared entry symbols.
        owners = {name: pages[uid] for uid, name, _ in exports.values()}
        for uid, (_, obj, _) in groups.items():
            section = ""
            for line in tool("readelf", "-Wr", obj).splitlines():
                if line.startswith("Relocation section "):
                    section = line.split("'")[1]
                    continue
                fields = line.split()
                if len(fields) < 5 or not fields[2].startswith("R_RISCV_"):
                    continue
                symbol = fields[4]
                if symbol not in owners or owners[symbol] == pages[uid]:
                    continue
                require(section.startswith(".rela.text") and
                        fields[2] in {"R_RISCV_CALL", "R_RISCV_CALL_PLT",
                                      "R_RISCV_JAL", "R_RISCV_RVC_JUMP"} and
                        fields[5:] == ["+", "0"],
                        "unsafe cross-page relocation " + obj + ": " + line)
        rules = ["SECTIONS {"]
        for n, members in sorted(slots.items()):
            rules.append(f".p{n} {BASE+n*PAGE:#x} : {{")
            for u in sorted(members):
                rules.append(groups[u][1] + "(.text* .rodata* .srodata*)")
            rules.append("}")
        rules += ["/DISCARD/ : { *(.comment .note.GNU-stack .riscv.attributes .debug*) }",
                  ".bad : { *(*) }", 'ASSERT(SIZEOF(.bad) == 0, "unsupported sections")', "}"]
        Path(tmp, "pages.ld").write_text("\n".join(rules))
        tool("ld", "--no-relax", "-m", "elf32lriscv", "-T", "pages.ld", "-o", "pages.elf",
             *(v[1] for v in groups.values()))
        symbols = {r[0]: int(r[2], 16) for r in map(str.split, tool("nm", "-Pg", "pages.elf").splitlines())}
        entries = {}
        functions = []
        entry_records = []
        for fid, (uid, name, version) in exports.items():
            pc = symbols[name]
            n = pages[uid]
            require(0 <= pc-BASE-n*PAGE < PAGE and pc % 2 == 0 and 0 < version < 2**32, name)
            require(old["entries"].get(fid, pc) == pc, "public address moved " + name)
            entries[fid] = pc
            functions.append(f"{{{fid},{n+1},{pc%PAGE},{version}}}")
            if footer_production:
                entry_records.append((int(fid),n+1,pc%PAGE,version))
        lines = ['#include "willos/wcode/pages.h"', f'_Static_assert(WILL_CODE_SIZE == {PAGE} && WILL_CODE_BASE == {BASE:#x}, "packed manifest geometry must match the target firmware");', 'static const will_code_page_t pages[] = {']
        def array(b):
            return "{" + ",".join(map(str, b)) + "}"
        provider_pages = []
        catalog_units = {}
        footer_records = []
        for manifest_i, (n, members) in enumerate(sorted(slots.items())):
            tool("objcopy", "-O", "binary", "-j", f".p{n}", "pages.elf", "page.bin")
            data = Path(tmp, "page.bin").read_bytes()
            # Leave the last halfword zero. No linked instruction can start
            # there and consume bytes from the next virtual page.
            require(0 < len(data) <= (16252 if footer else PAGE - 2), "image crosses page/Footerguard")
            digest = hashlib.sha256(data.ljust(PAGE,bytes(1))).digest()
            layout = hashlib.sha256(json.dumps({k:v for k,v in entries.items() if (v-BASE)//PAGE == n},
                                               sort_keys=True).encode()).digest()
            provider = groups[members[0]][0]["provider"]
            version = max(groups[u][0]["version"] for u in members)
            lines.append("{{.id=%d,.provider=%d,.abi=1,.version=%d,.logical_address=%d,"
                         ".byte_size=%d,.sha256=%s},%s}," %
                         (n+1,provider,version,BASE+n*PAGE,len(data),array(digest),array(layout)))
            catalog_units[n] = (provider, version, len(data), hashlib.sha256(data).digest())
            if footer_production:
                footer_records.append((n+1,provider,1,version,BASE+n*PAGE,len(data),digest,layout))
            (stage / f"page-{n+1}.bin").write_bytes(data)
            if provider_c == provider:
                provider_pages.append((n+1,manifest_i,len(data),data))
        lines += ["};", "static const will_code_entry_t entries[] = {"+",".join(functions)+"};",
                  "const will_code_manifest_t will_pages = {pages,entries,%d,%d};" %
                  (len(slots),len(entries))]
        # Emit the callable catalog from the actual final page assignment. Input
        # object IDs, page IDs and function versions are different namespaces.
        # The full image fingerprint fences independently rebuilt dependencies.
        graph = {int(f["id"]): sorted((d["id"], d["version"]) for d in f.get("depends", []))
                 for g, _, _ in groups.values() for f in g["functions"]}
        generation = hashlib.sha256(json.dumps([
            PAGE, sorted((n, p, v, sz, h.hex()) for n, (p, v, sz, h) in catalog_units.items()),
            sorted((int(f), pc, exports[f][2]) for f, pc in entries.items()), sorted(graph.items())
        ], separators=(",", ":")).encode()).digest()[:16]
        if footer:
            # Both authenticated identities bind the same image generation,
            # but Catalog hashes effective bytes while pages hash padded 16KiB.
            for k,line in enumerate(lines):
                if line.startswith("{{.id="):
                    lines[k]=line.replace(".byte_size=", ".build_id="+array(generation)+",.byte_size=",1)
        if footer_production:
            canonical = b"WILLOS-FOOTER-MANIFEST-3\0" + struct.pack("<II",len(slots),len(entries))
            for pid,provider,abi,version,va,length,digest,layout in footer_records:
                canonical += struct.pack("<6I",pid,provider,abi,version,va,length) + generation + digest + layout
            for e in entry_records:
                canonical += struct.pack("<4I",*e)
            identity=hashlib.sha256(canonical).digest()
            lines.append("const will_code_footer_manifest_t will_footer_manifest = "
                         "{.manifest=&will_pages,.format=WILL_CODE_MANIFEST_FOOTER_V3,.sha256=%s};" % array(identity))
        lines.append("static const will_code_unit_t packed_units[] = {")
        for n, (provider, version, length, digest) in sorted(catalog_units.items()):
            lines.append("{.id=%d,.provider=%d,.abi=1,.version=%d,.logical_address=%d,"
                         ".byte_size=%d,.build_id=%s,.sha256=%s}," %
                         (n+1, provider, version, BASE+n*PAGE, length, array(generation), array(digest)))
        lines.append("};")
        funcs = []
        for fid in sorted(graph):
            key = str(fid)
            uid, name, _ = exports[key]
            deps = graph[fid]
            if deps:
                # The closure resolver is page-granular. Export versions were
                # already validated above; convert each dependency to its page version.
                encoded = ",".join("{%d,%d}" % (target, catalog_units[pages[exports[str(target)][0]]][1])
                                   for target, _ in deps)
                lines.append("static const will_code_dependency_t deps_%d[] = {%s};" % (fid, encoded))
            funcs.append("{%d,%d,%s,%s,%d}" % (fid, pages[uid]+1, json.dumps(name),
                         ("deps_%d" % fid) if deps else "NULL", len(deps)))
        lines += ["static const will_code_function_t packed_functions[] = {" + ",".join(funcs) + "};",
                  "const will_code_catalog_t will_pages_catalog = {packed_units,packed_functions,%d,%d};" %
                  (len(slots), len(funcs))]
        (stage / "pages.c").write_text("\n".join(lines)+"\n")
        artifacts = ["pages.c"] + [f"page-{n+1}.bin" for n in sorted(slots)]
        (stage / lock.name).write_text(json.dumps({"groups": pages, "entries": entries, "page_size": PAGE, "base": BASE}, indent=2) + "\n")
        if provider_c is not None:
            require(1 <= provider_c <= 8 and provider_pages, "no packed pages for selected provider")
            header_name = f"provider-{provider_c}.h"
            header = (
                '#pragma once\n#include "willos/wcode/pages.h"\n'
                '#include "willos/runtime/runtime.h"\n'
                'extern const will_code_manifest_t will_pages;\n'
                'extern const will_code_catalog_t will_pages_catalog;\n'
                'extern const will_runtime_code_t will_provider_images[];\n'
                'extern const unsigned will_provider_image_count;\n'
                'will_status_t will_provider_register_local(will_code_space_t *, will_node_id_t);\n'
            )
            if footer_production:
                header += 'extern const will_code_footer_manifest_t will_footer_manifest;\n'
            (stage / header_name).write_text(header)
            artifacts.append(header_name)
            provider_lines = [
                f'#include "{header_name}"',
                f'_Static_assert(WILL_CODE_SIZE == {PAGE} && WILL_CODE_BASE == {BASE:#x}, "packed page geometry");'
            ]
            for pid, _, _, data in provider_pages:
                provider_lines.append(f'static const uint8_t image_{pid}[WILL_CODE_SIZE] __attribute__((aligned(WILL_CODE_SIZE))) = {array(data)};')
            provider_lines.append('const will_runtime_code_t will_provider_images[] = {')
            for pid, _, length, _ in provider_pages:
                provider_lines.append(f'{{.id={pid},.size={length},.bytes=image_{pid}}},')
            provider_lines += [
                '};',
                f'const unsigned will_provider_image_count = {len(provider_pages)};',
                'will_status_t will_provider_register_local(will_code_space_t *s, will_node_id_t self) {',
                f'    if (self != {provider_c}) return WILL_ERR_INVALID;',
                '    will_status_t rc;'
            ]
            for pid, manifest_i, _, _ in provider_pages:
                provider_lines.append(f'    rc=will_wcode_register_local_image(s,self,&will_pages.pages[{manifest_i}],image_{pid},sizeof image_{pid}); if(rc) return rc;')
            provider_lines += ['    return WILL_OK;', '}']
            name = f"provider-{provider_c}.c"
            (stage / name).write_text("\n".join(provider_lines)+"\n")
            artifacts.append(name)
        artifacts.append(lock.name)
        (stage / marker.name).write_text("".join(
            hashlib.sha256((stage / name).read_bytes()).hexdigest() + "  " + name + "\n"
            for name in artifacts))
        # The checksum file is the publication boundary for downstream builds.
        for name in artifacts + [marker.name]:
            (stage / name).replace(dest / name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("manifest", type=Path)
    parser.add_argument("dest", type=Path)
    parser.add_argument("--prefix", default="riscv32-esp-elf-")
    parser.add_argument("--page-size", type=int, choices=(16384,65536), default=16384)
    parser.add_argument("--provider-c", type=int, choices=range(1,9), help="Generate aligned immutable XIP sources for this provider")
    parser.add_argument("--footer",action="store_true",help="Reserve the 128-byte footer and four-byte guard; bind build generation")
    parser.add_argument("--footer-production",action="store_true",help="Emit production Footer v3 whole-manifest wrapper (implies --footer)")
    args = parser.parse_args()
    build(args.manifest,args.dest,args.prefix,args.page_size,args.provider_c,args.footer,args.footer_production)
