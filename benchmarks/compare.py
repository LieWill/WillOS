#!/usr/bin/env python3
"""Compare complete, revalidated v2 paired runs in chronological AB/BA order."""
import argparse
from collections import defaultdict
import csv
from datetime import datetime
import io
import json
from pathlib import Path
import statistics
from contextlib import redirect_stdout

from bench_protocol import hex_id, require
from report import summarize

METRICS = ("mean_us", "p50_us", "p95_us", "p99_us", "max_us", "ops_s", "MiB_s")
COMMON = ("version", "idf", "sdk", "sdkconfig", "suite", "count", "warm",
          "moves", "cold", "mode", "channel", "master", "frame", "link")

def load_run(folder):
    # Never trust edited summary.csv alone or an old v1 report. Re-run the
    # validator on the raw, capture-bound serial bytes every time.
    with redirect_stdout(io.StringIO()):
        summarize(folder)
    profile = json.loads((folder / "profile.json").read_text(encoding="utf-8"))
    capture = json.loads((folder / "capture.json").read_text(encoding="utf-8"))
    with (folder / "summary.csv").open(newline="", encoding="utf-8") as handle:
        rows = {(int(r["node"]), r["case"], int(r["bytes"])): r for r in csv.DictReader(handle)}
    return profile, capture, rows

def compare(pairs, baseline, candidate):
    require(hex_id(baseline, 40) and hex_id(candidate, 40) and baseline != candidate,
            "provide distinct full source SHAs")
    require(len(pairs) >= 2, "at least 2 paired runs with reciprocal AB/BA order required")
    seen_dirs, nonces, groups, builds = set(), set(), defaultdict(set), {}
    common = None
    previous_end = None
    output = []
    for i, pair in enumerate(pairs, 1):
        loaded = []
        for path in pair:
            path = path.resolve()
            require(path not in seen_dirs, "reused run folder")
            seen_dirs.add(path)
            cfg, meta, rows = load_run(path)
            require(cfg["nonce"] not in nonces, "reused run nonce")
            nonces.add(cfg["nonce"])
            env = {k: cfg[k] for k in COMMON}
            if common is None:
                common = env
            require(env == common, f"{path}: different SDK/config/suite/workload/link")
            started = datetime.fromisoformat(meta["armed_at"])
            finished = datetime.fromisoformat(meta["finished_at"])
            require(previous_end is None or started >= previous_end,
                    "runs must be listed chronologically and not overlap")
            previous_end = finished
            role = (cfg["physical"]["1"], cfg["physical"]["2"])
            require(cfg["source"] in (baseline, candidate), f"{path}: unexpected source")
            key = cfg["source"], role
            identity = cfg["firmware"], cfg["apps"]
            if key not in builds:
                builds[key] = identity
            require(builds[key] == identity, "rebuild or physical role binary changed within A/B series")
            loaded.append((cfg, rows))
        (left, lrows), (right, rrows) = loaded
        require(left["source"] != right["source"], "each pair needs one baseline and one candidate")
        require(left["physical"] == right["physical"], "physical roles changed inside pair")
        role = left["physical"]["1"] + left["physical"]["2"]
        order = "AB" if left["source"] == baseline else "BA"
        groups[role].add(order)
        a, b = (lrows, rrows) if order == "AB" else (rrows, lrows)
        require(a.keys() == b.keys(), "different operation sets")
        for (node, case, size), row in a.items():
            other = b[node, case, size]
            require(row["samples"] == other["samples"] and row["ops_per_sample"] == other["ops_per_sample"],
                    "different per-case sampling")
            for metric in METRICS:
                if metric == "MiB_s" and not size:
                    continue
                if metric in ("ops_s", "MiB_s"):
                    # Avoid rounding a tiny 4-byte rate to zero before taking
                    # ratios; derive it from the same normalized mean.
                    scale = 1e6 if metric == "ops_s" else 1e6*size/2**20
                    x, y = scale / float(row["mean_us"]), scale / float(other["mean_us"])
                else:
                    x, y = float(row[metric]), float(other[metric])
                require(x > 0 and y > 0, "invalid comparison metric")
                output.append(dict(pair=i, physical=role, order=order, node=node,
                                   case=case, bytes=size, metric=metric, baseline=x, candidate=y,
                                   change_pct=round(100 * (y/x-1), 4)))
    require(all(order == {"AB", "BA"} for order in groups.values()),
            "each physical role arrangement must contain both AB and BA")
    for role in groups:
        key_a = baseline, tuple(role)
        key_b = candidate, tuple(role)
        require(builds[key_a][0] != builds[key_b][0],
                "same firmware tree hash for baseline and candidate")
    return output, common

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--baseline", required=True)
    p.add_argument("--candidate", required=True)
    p.add_argument("--pair", action="append", nargs=2, type=Path, metavar=("FIRST", "SECOND"),
                   required=True, help="one chronological pair; repeat for AB and BA")
    p.add_argument("--out", type=Path, required=True, help="new analysis directory")
    args = p.parse_args()
    try:
        require(not args.out.exists(), "output directory already exists")
        rows, cfg = compare(args.pair, args.baseline, args.candidate)
        args.out.mkdir(parents=True, exist_ok=False)
        with (args.out/"paired.csv").open("w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
        grouped = defaultdict(list)
        for r in rows:
            grouped[r["physical"],r["node"],r["case"],r["bytes"],r["metric"]].append(r)
        lines = ["# WillOS v2 同口径 AB/BA 对照", "",
                 f"Baseline: {args.baseline}", f"Candidate: {args.candidate}",
                 f"模式 {cfg['mode']}，SDK {cfg['idf']}，信道 {cfg['channel']}，"
                 "双方 SDK 回调率证据均为24 Mbps；没有空口抓包。", "",
                 "每一行是配对变化百分比的中位数和最小/最大值；不将多个轮次的P95再称作合并样本P95。"
                 "单次 n=5 的 cold/reopen/hot 的 P95/P99 等于最大值。", "",
                 "|物理角色1/2|节点|用例|字节|指标|配对数|中值%|最小%|最大%|",
                 "|---|---:|---|---:|---|---:|---:|---:|---:|"]
        for (physical,node,case,size,metric), values in sorted(grouped.items()):
            changes = [r["change_pct"] for r in values]
            lines.append(f"|{physical}|{node}|{case}|{size}|{metric}|{len(changes)}|"
                         f"{statistics.median(changes):+.2f}|{min(changes):+.2f}|{max(changes):+.2f}|")
        lines += ["", "负延迟变化是改善，正吞吐/ops_s变化是改善；不要跨不同操作或物理角色合并。"
                  "仍须核对相同板位、距离、方向、供电、SDK补丁及 Flash 槽初态；本程序不能观察所有物理条件。"]
        (args.out/"comparison.md").write_text("\n".join(lines)+"\n",encoding="utf-8")
        print(args.out/"comparison.md")
    except (OSError,ValueError,KeyError,TypeError) as exc:
        p.exit(1, f"INVALID: {exc}\n")

if __name__ == "__main__":
    main()
