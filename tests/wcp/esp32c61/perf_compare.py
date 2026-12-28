#!/usr/bin/env python3
"""Summarize the 100-round paired C61 benchmark; see --help.

Only emit parsed numerical perf records, not boot logs/device identifiers.
Timing units are microseconds; trace timestamps are local monotonic ms.
Percentiles use nearest rank (ceil(p*n)), including P50. Five code samples
are descriptive only; their P95/P99 are not population tail estimates.
"""
import argparse
from collections import defaultdict
import csv
import math
from pathlib import Path
import statistics
import sys


STAGES = ("prepare", "auth", "data", "ready", "finish")
RESULT_FIELDS = (
    "reason", "tx", "rx", "retries", "mac_failed", "min_internal",
    "min_psram", "largest_internal", "largest_psram", "stack",
    "fragment_retries", "busy_windows",
)
MOVE_FIELDS = (
    "retries", "fast", "q0", "q1", "q2", "mac_ok", "mac_fail",
    "fragment_retries", "busy_windows",
)
CODE_FIELDS = ("bytes", "downloads", "flash_hits", "recovered", "writes", "erases")
CODE_STAGES = ("pull", "erase", "write", "verify", "commit", "map")


def values(fields):
    result = {}
    for field in fields:
        if "=" in field:
            key, value = field.split("=", 1)
            result[key] = int(value)
    return result


def read_log(path, allow_missing_one_move=False):
    data = defaultdict(list)
    role = None
    passed = False
    counts = defaultdict(int)

    def append(key, value):
        data[key].append(value)

    def counters(prefix, fields, allowed):
        for key in allowed:
            if key in fields:
                append((prefix + "." + key, "count"), fields[key])

    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        if "perf," not in line:
            continue
        rec = line[line.index("perf,"):].strip().split(",")
        event = rec[1]
        if "FAIL" in rec:
            raise ValueError("firmware reported failure")
        if event == "start":
            if role is not None:
                raise ValueError("multiple starts")
            role = int(rec[2])
        elif event == "result":
            if passed or role != int(rec[2]) or rec[3] != "PASS":
                raise ValueError("invalid or duplicate result")
            fields = values(rec[4:])
            if fields.get("reason") != 0:
                raise ValueError("nonzero firmware status")
            passed = True
            for key in RESULT_FIELDS:
                if key in fields:
                    unit = "bytes" if key.startswith(("min_", "largest_")) or key == "stack" else "count"
                    append(("result." + key, unit), fields[key])
        elif event == "move":
            dest = int(rec[2])
            if role != dest:
                raise ValueError("migration destination does not match log role")
            counts["move"] += 1
            operation = f"move.{3-dest}_to_{dest}"
            append((operation, "us"), int(rec[3]))
            counters(operation, values(rec[4:]), MOVE_FIELDS)
        elif event == "fetch":
            counts["fetch" + rec[2]] += 1
            append(("fetch." + rec[2] + "B", "us"), int(rec[3]))
        elif event == "code":
            kind = rec[2]
            if kind not in ("cold", "reopen"):
                continue
            fields = values(rec[3:])
            counts[kind] += 1
            prefix = "code." + kind
            append((prefix + ".open", "us"), fields["open_us"])
            append((prefix + ".load", "us"), fields["load_us"])
            append((prefix + ".open_plus_load", "us"), fields["open_us"] + fields["load_us"])
            counters(prefix, fields, CODE_FIELDS)
        elif event == "hot":
            fields = values(rec[2:])
            counts["hot"] += 1
            append(("code.hot", "us_per_call"), fields["us"] / fields["calls"])
            counters("code.hot", fields, ("calls", "hits"))
        elif event == "radio":
            fields = values(rec[2:])
            counts["radio"] += 1
            append(("code.radio", "us"), fields["us"])
            counters("code.radio", fields, ("pulls",))
        elif event == "code_stages":
            fields = values(rec[2:])
            for key in CODE_STAGES:
                if key in fields:
                    append(("code.stage." + key, "us"), fields[key])
        elif event == "trace":
            if int(rec[2]) != role:
                raise ValueError("trace role does not match log role")
            append(("trace.records", "count"), 1)
            valid = int(rec[5])
            stamps = [int(x) for x in rec[6:11]]
            for i, name in enumerate(STAGES):
                if valid & (1 << i):
                    append(("trace.observed." + name, "count"), 1)
            for i in range(len(STAGES)):
                for j in range(i+1, len(STAGES)):
                    if valid & (1 << i) and valid & (1 << j):
                        delta = stamps[j] - stamps[i]
                        if delta >= 0:
                            append((f"trace.{STAGES[i]}_to_{STAGES[j]}", "ms"), delta)
                        else:
                            append((f"trace.reverse.{STAGES[i]}_to_{STAGES[j]}", "count"), 1)
        elif event == "local":
            fields = values(rec[2:])
            append((f"local.{fields['size']}B.read", "us_per_op"), fields["read_us"] / fields["n"])
            append((f"local.{fields['size']}B.write", "us_per_op"), fields["write_us"] / fields["n"])

    if not passed or role not in (1, 2):
        raise ValueError("missing complete passing run")
    if counts["move"] != 100:
        if not (allow_missing_one_move and counts["move"] == 99):
            raise ValueError("expected 100 migration samples per destination")
        print("warning: one migration timing record missing from passing log; using 99 samples", file=sys.stderr)
    if role == 1:
        expected = {"fetch4": 200, "fetch4096": 200, "cold": 5, "reopen": 5,
                    "radio": 5, "hot": 5}
        for key, n in expected.items():
            if counts[key] != n:
                raise ValueError(f"expected {n} {key} samples, got {counts[key]}")
    return role, data


def stats(v):
    v = sorted(v)
    n = len(v)
    p = lambda q: v[max(0, math.ceil(q * n) - 1)]
    return [n, round(statistics.mean(v), 3), p(.5), p(.95), p(.99), v[-1],
            round(sum(v), 3)]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--run", nargs=3, action="append", required=True,
                    metavar=("LABEL", "BOARD_A_LOG", "BOARD_B_LOG"),
                    help="Repeat for base, swap, final-normal, final-swap. Keep A/B physical order fixed.")
    ap.add_argument("--allow-missing-one-move", action="append", default=[], metavar="LABEL",
                    help="Permit exactly one missing move timing row in an explicitly named, otherwise complete dual-PASS run; never impute the sample.")
    args = ap.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["run", "board", "role", "metric", "unit", "n", "mean",
                  "p50", "p95", "p99", "max", "sum"])
    for label, pa, pb in args.run:
        logs = []
        for board, path in (("A", pa), ("B", pb)):
            try:
                role, data = read_log(path, label in args.allow_missing_one_move)
            except (ValueError, IndexError, KeyError, OSError) as exc:
                ap.error(f"{label} board {board}: {exc.__class__.__name__}: {exc}")
            logs.append((board, role, data))
        if {log[1] for log in logs} != {1, 2}:
            ap.error(f"{label}: need exactly one board of each role")
        for board, role, data in logs:
            for (metric, unit), v in sorted(data.items()):
                out.writerow([label, board, role, metric, unit, *stats(v)])


if __name__ == "__main__":
    main()
