#!/usr/bin/env python3
"""Check or refresh only public compatibility copies.

No generated sdkconfig, build output, pair.h, wcp_local_profile.h or
config/local files are scanned/written. The canonical config/ tree wins.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
CONFIG = ROOT / "config"
GROUPS = ("profiles", "partitions", "templates")
PUBLIC = ("firmware/", "tests/", "benchmarks/")
DEFINITIONS = re.compile(r"^\s*(?:config|menuconfig|choice)\s+(WILL_[A-Z0-9_]+)", re.M)
WILL_VALUE = re.compile(r"^\s*(?:#\s*)?CONFIG_(WILL_[A-Z0-9_]+)(?:=|\s+is not set)", re.M)


def normalized(path):
    return path.read_bytes().replace(b"\r\n", b"\n")


def is_public_asset(group, name):
    path = Path(name)
    if not name.startswith(PUBLIC):
        return False
    if group == "profiles":
        return re.fullmatch(r"sdkconfig\.[A-Za-z0-9][A-Za-z0-9.-]*", path.name) is not None and path.name != "sdkconfig.old"
    if group == "partitions":
        return path.suffix == ".csv"
    return group == "templates" and path.name.endswith(".h.example")


def no_symlink(path):
    return path.resolve().is_relative_to(ROOT.resolve()) and not any(
        p.is_symlink() for p in (path, *path.parents) if p != ROOT and p.is_relative_to(ROOT))


def legacy_copies():
    for group in GROUPS:
        for src in sorted((CONFIG / group).rglob("*")):
            if not src.is_file():
                continue
            name = src.relative_to(CONFIG / group).as_posix()
            # Generic config/profiles/*.defaults fragments have no old alias.
            if is_public_asset(group, name):
                yield src, ROOT / name


def git_files():
    data = subprocess.check_output(["git", "-C", str(ROOT), "ls-files", "-z", "--cached",
                                    "--others", "--exclude-standard"])
    return {x.decode("utf-8") for x in data.split(b"\0") if x}


def validate(sync=False):
    errors = []
    symbols = {}
    canonical = list((CONFIG / "kconfig").rglob("Kconfig*"))
    for path in canonical:
        if not path.is_file() or not no_symlink(path):
            continue
        for symbol in DEFINITIONS.findall(path.read_text(encoding="utf-8")):
            if symbol in symbols:
                errors.append(f"duplicate definition {symbol}: {symbols[symbol]} / {path.relative_to(ROOT)}")
            symbols[symbol] = path.relative_to(ROOT)
        legacy = ROOT / path.relative_to(CONFIG / "kconfig")
        if not legacy.is_file() or not no_symlink(legacy):
            errors.append(f"missing component discovery shim {legacy.relative_to(ROOT)}")
            continue
        refs = re.findall(r'^\s*rsource\s+"([^"]+)"', legacy.read_text(), re.M)
        if sum((legacy.parent / ref).resolve() == path.resolve() for ref in refs) != 1:
            errors.append(f"shim must include exactly one canonical definition file: {legacy.relative_to(ROOT)}")
    copies = list(legacy_copies())
    names = {dst.relative_to(ROOT).as_posix() for _, dst in copies}
    for src, dst in copies:
        if not no_symlink(src) or not no_symlink(dst):
            errors.append(f"unsafe mirror path: {dst.relative_to(ROOT)}")
            continue
        if not dst.is_file() or normalized(src) != normalized(dst):
            if sync:
                # Canonical paths are constrained to public asset types.
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(src.read_bytes())
                print(f"sync {dst.relative_to(ROOT)}")
            else:
                errors.append(f"stale public mirror: {dst.relative_to(ROOT)} (run config/sync_legacy.py --sync)")
    for path in (CONFIG / "profiles").rglob("*"):
        name = path.relative_to(CONFIG / "profiles").as_posix()
        generic = "/" not in name and path.suffix == ".defaults"
        if not path.is_file() or not (generic or is_public_asset("profiles", name)) or not no_symlink(path):
            continue
        for symbol in WILL_VALUE.findall(path.read_text(encoding="utf-8")):
            if symbol not in symbols:
                errors.append(f"undefined {symbol} in {path.relative_to(ROOT)}")
        # ESP-IDF interprets filenames relative to the project, not the
        # defaults file. Generic fragments are not project-specific.
        text = path.read_text()
        if match := re.search(r'^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="([^"]+)"', text, re.M):
            project = ROOT / path.relative_to(CONFIG / "profiles").parent
            actual = (project / match.group(1)).resolve()
            if not actual.is_file() or not actual.is_relative_to(CONFIG / "partitions"):
                errors.append(f"noncentral/missing partition layout in {path.relative_to(ROOT)}")
    for name in git_files():
        if not name.startswith(PUBLIC):
            continue
        path = ROOT / name
        if not path.is_file() or not no_symlink(path):
            continue
        if path.name.startswith("Kconfig"):
            if DEFINITIONS.search(path.read_text()):
                errors.append(f"noncentral WillOS Kconfig definition: {name}")
        if (is_public_asset("profiles", name) or is_public_asset("templates", name)) and name not in names:
            errors.append(f"noncentral public profile/template: {name}")
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print(f"PASS: {len(symbols)} unique Kconfig symbols, {len(copies)} public compatibility copies")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sync", action="store_true", help="refresh public mirrors from config/")
    args = parser.parse_args()
    return validate(args.sync)


if __name__ == "__main__":
    sys.exit(main())
