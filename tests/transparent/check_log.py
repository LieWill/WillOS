#!/usr/bin/env python3
"""Validate a saved standalone probe serial log. Does not access hardware."""
import argparse
import re
from pathlib import Path

def check(data):
    # A reboot/repeated RUN must not combine partial observations from two sessions.
    runs=data.split("WILL_PROBE READY type RUN (no automatic test)")
    if len(runs)<2:
        raise ValueError("missing READY")
    latest=runs[-1]
    if re.search(r"WILL_PROBE (?:FAIL|SKIP)",latest):
        raise ValueError("probe reported FAIL/SKIP; investigate before enabling")
    if not re.search(r"WILL_PROBE BUDGET mmu=16384 entries=512\b",latest):
        raise ValueError("missing real MMU geometry")
    if not re.search(r"WILL_PROBE MAP size=16384 va=[0-9a-fA-F]+ pa=[0-9a-fA-F]+",latest):
        raise ValueError("missing PSRAM evidence")
    # 2 denied pages x 3 access widths x 2 offsets x 2 access types = 24;
    # one guarded instruction and one successful precise store retry = 26.
    if not re.search(r"WILL_PROBE PASS DATA faults=26 guard=1 before=feedbeef\b",latest,re.I):
        raise ValueError("incorrect trap/retry counts")
    if "WILL_PROBE PASS COMBINED" not in latest:
        raise ValueError("missing combined PASS")
    return True

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("log",type=Path)
    a=p.parse_args()
    try:
        check(a.log.read_text(errors="replace"))
    except ValueError as exc:
        p.exit(1,f"FAIL: {exc}\n")
    print("PASS: combined standalone probe evidence; not a WDSM physical migration benchmark")

if __name__=="__main__":
    main()
