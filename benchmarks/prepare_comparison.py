#!/usr/bin/env python3
"""Overlay only the common v2 benchmark into a fresh detached history checkout.

No private pair.h/config/local, generated sdkconfig, application image or run log is copied.
The historical firmware tree is left at the selected exact revision.
"""
import argparse
from pathlib import Path
import shutil
import subprocess

from build_identity import CONFIG_FILES

BASELINE = "852fe8d1eccb7e1e41c5578526c2d34e20a17b12"
V3 = "c9491b01b392d0fb6395032ada2b8e35c0aea447"
FILES = (
    "build_identity.py", "bench_protocol.py", "capture.py", "report.py", "compare.py",
    "c61/CMakeLists.txt", "c61/main/CMakeLists.txt", "c61/main/suite.c", "c61/main/run_command.h",
    "c61/main/pair.h.example", "c61/partitions.csv", "c61/sdkconfig.defaults", ".gitignore",
)

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", type=Path, help="new, nonexistent worktree directory")
    p.add_argument("--revision", choices=(BASELINE, V3), default=BASELINE,
                   help="previous formal default or original unmodified V3")
    args = p.parse_args()
    suite = Path(__file__).resolve().parent
    root = suite.parent
    dest = args.directory.resolve()
    if dest.exists():
        p.error("target already exists; do not overwrite an existing worktree")
    subprocess.run(["git", "-C", str(root), "worktree", "add", "--detach",
                    str(dest), args.revision], check=True)
    for file in FILES:
        target = dest / "benchmarks" / file
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(suite / file, target)
    # Copy only public common benchmark inputs, not current firmware Kconfig
    # or production defaults, and never copy config/local pairing credentials.
    for file in CONFIG_FILES:
        target = dest / file
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(root / file, target)
    print(f"Prepared {dest} at {args.revision}; install matching private pair.h separately.")
    print("Do not commit this overlay to the historical revision.")

if __name__ == "__main__":
    main()
