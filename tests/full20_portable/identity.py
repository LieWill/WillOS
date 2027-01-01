#!/usr/bin/env python3
"""Embed non-secret source, suite, ESP-IDF and effective sdkconfig identities.

Hash the actual files/patches, not the printed IDF version. The private pairing
header deliberately stays outside the suite digest; the embedded application
ELF digest also distinguishes the two role-specific binaries. No source/diff
text or pairing credentials are exported.
"""
import argparse
import hashlib
from pathlib import Path
import subprocess

CONFIG_FILES = (
    "config/.gitignore", "config/project.cmake",
    "config/profiles/benchmarks/c61/sdkconfig.defaults",
    "config/partitions/benchmarks/c61/partitions.csv",
    "config/templates/benchmarks/c61/main/pair.h.example",
)

SUITE_FILES = (
    "build_identity.py", "c61/CMakeLists.txt", "c61/main/CMakeLists.txt",
    "c61/main/mmu16_vectors.inc",
    "c61/main/suite.c", "c61/main/run_command.h", "c61/partitions.csv", "c61/sdkconfig.defaults",
) + tuple("../" + name for name in CONFIG_FILES)

def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args])

def field(h, value):
    if isinstance(value, str):
        value = value.encode()
    h.update(len(value).to_bytes(8, "big"))
    h.update(value)

def hash_files(root, names):
    h = hashlib.sha256()
    for name in sorted(set(names)):
        field(h, name)
        p = root / name
        if p.is_symlink():
            field(h, "link")
            field(h, p.readlink().as_posix())
        elif p.is_file():
            field(h, "file")
            field(h, p.read_bytes())
        else:
            field(h, "absent")
    return h.hexdigest()

def listed(root, *args):
    return [n.decode("utf-8") for n in git(root, "ls-files", "-z", *args).split(b"\0") if n]

def tree(root, subtree):
    return hash_files(root, listed(root, "--", subtree) +
                      listed(root, "--others", "--exclude-standard", "--", subtree))

def firmware_identity(root):
    original = tree(root, "firmware")
    # Historical worktrees have no central production definitions: the common
    # benchmark overlay must not change their firmware identity.
    if not (root / "config/kconfig/firmware").is_dir():
        return original
    h = hashlib.sha256()
    field(h, original)
    for subtree in ("config/kconfig/firmware", "config/profiles/firmware",
                    "config/partitions/firmware"):
        field(h, subtree)
        field(h, tree(root, subtree))
    return h.hexdigest()

def sdk_identity(sdk):
    h = hashlib.sha256()
    def repository(root, relative):
        field(h, relative)
        field(h, git(root, "rev-parse", "HEAD").strip())
        # This includes staged/unstaged tracked patches and deletions and
        # hashes non-ignored new sources without exposing their contents.
        field(h, git(root, "diff", "--binary", "--no-ext-diff", "HEAD", "--"))
        field(h, hash_files(root, listed(root, "--others", "--exclude-standard")))
    repository(sdk, ".")
    status = git(sdk, "submodule", "status", "--recursive").decode("utf-8")
    # Store path, object and local modification state for nested SDK code.
    field(h, status)
    for entry in status.splitlines():
        if not entry or entry[0] == "-":
            continue
        path = entry[42:].split(" (", 1)[0]
        repository(sdk / path, path)
    return h.hexdigest()

def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("source", "suite", "sdk", "sdkconfig", "out"):
        p.add_argument("--" + name, type=Path, required=True)
    p.add_argument("--mode", choices=("network",), default="network")
    p.add_argument("--snapshot", action="store_true")
    p.add_argument("--migration", action="store_true")
    args = p.parse_args()
    names = [str(x.relative_to(args.source)) for sub in ("firmware","config") for x in (args.source/sub).rglob("*") if x.is_file() and "local" not in x.relative_to(args.source).parts]
    firmware = hash_files(args.source, names)
    source = firmware[:40] # explicit content-ID, NOT git commit
    sdk = sdk_identity(args.sdk)
    extra = ("snapshot/probe.h",) if args.snapshot else ("migration/probe.h",) if args.migration else ()
    suite = hash_files(args.suite, [str(x.relative_to(args.suite)) for x in args.suite.rglob("*") if x.is_file() and "__pycache__" not in x.parts])
    config = hashlib.sha256(args.sdkconfig.read_bytes()).hexdigest()
    values = {
        "BENCH_SOURCE": source, "BENCH_FIRMWARE_HASH": firmware,
        "BENCH_SDK_HASH": sdk, "BENCH_SDKCONFIG_HASH": config, "BENCH_SUITE_HASH": suite,
    }
    content = "/* Generated values, never commit this header. */\n#pragma once\n"
    for name, value in values.items():
        content += f'#define {name} "{value}"\n'
    content += f"#define BENCH_FULL {int(args.mode == 'full')}\n"
    if args.migration:
        content += "#define BENCH_MIGRATION 1\n"
    if args.snapshot:
        content += "#define BENCH_SNAPSHOT 1\n"
    if source == "852fe8d1eccb7e1e41c5578526c2d34e20a17b12":
        content += "#define BENCH_BASELINE_852 1\n"
    args.out.parent.mkdir(parents=True, exist_ok=True)
    if not args.out.exists() or args.out.read_text(encoding="utf-8") != content:
        args.out.write_text(content, encoding="utf-8")

if __name__ == "__main__":
    main()
