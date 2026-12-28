#!/usr/bin/env python3
"""Validate and summarize a complete WillOS dual-C61 v1 capture."""
import argparse
import csv
import json
import math
import statistics
from collections import defaultdict
from pathlib import Path

# node, operation, bytes per operation -> samples, operations per sample
CASES = {
    (2, "write", 4096): (100, 32), (2, "read", 4096): (100, 32),
    (1, "fetch", 4): (100, 1), (1, "fetch", 4096): (100, 1),
    (1, "move", 4096): (100, 1), (2, "move", 4096): (100, 1),
    (1, "rpc", 4): (100, 1), (1, "rpc", 4096): (100, 1),
    (1, "cold", 65536): (5, 1), (1, "reopen", 65536): (5, 1),
    (1, "hot", 0): (5, 1000),
}
FIELDS = {
    "BEGIN": "node version idf count warm cold channel master frame",
    "TOTAL": ("node tx rx retries fast fragment mac_failed dropped auth_failed ctrl_wait_ms "
              "data_wait_ms feedback_late avoided min_heap largest min_psram stack loader_stack"),
    "STAGE": ("node case i open_us plan_us lookup_us pulls radio_us wait_us erase_us write_us "
              "verify_us commit_us map_us pipeline fallback bounce bounce_fallback sectors internal external"),
    "SAMPLE": "node case bytes ops i us retry fast mac_fail busy queue_ms",
    "END": "node status reason",
}


def require(condition, why):
    if not condition:
        raise ValueError(why)


def read_log(path, node):
    data = defaultdict(list)
    for number, line in enumerate(path.read_text(errors="replace", encoding="utf-8").splitlines(), 1):
        if "BENCH_" not in line:
            continue
        where = f"{path}:{number}"
        tag, *tokens = line.split("BENCH_", 1)[1].split()
        require(tag in FIELDS, where)
        require(not data["END"] and (tag == "BEGIN" or data["BEGIN"]), where)
        row = dict(t.split("=", 1) for t in tokens)
        if tag == "END" and row.get("status") != "PASS":
            raise ValueError(f"{where} {line}")
        require(len(row) == len(tokens) and set(row) == set(FIELDS[tag].split()), where)
        for key, value in row.items():
            if key not in ("case", "idf", "status"):
                require(value.isdecimal(), f"{where} invalid {key}")
                row[key] = int(value)
        require(row["node"] == node, f"{where} wrong node")
        data[tag].append(row)
    for tag in ("BEGIN", "TOTAL", "END"):
        require(len(data[tag]) == 1, f"{path}: expected one {tag}")
    require(data["END"][0]["reason"] == 0, f"{path}: nonzero reason")
    return data


def write_csv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as out:
        writer = csv.DictWriter(out, fieldnames=rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)


def summarize(folder):
    capture = folder / "capture.json"
    if capture.exists():
        meta = json.loads(capture.read_text(encoding="utf-8"))
        require(not meta["error"] and all(meta["nodes"][str(n)]["status"] == "pass"
                                         for n in (1, 2)), "failed capture")
    runs = [read_log(folder / f"node{n}.log", n) for n in (1, 2)]
    configs = [{k: v for k, v in r["BEGIN"][0].items() if k != "node"} for r in runs]
    cfg = configs[0]
    require(cfg == configs[1] and cfg["version"] == 1 and cfg["count"] == 100 and
            cfg["warm"] == 3 and cfg["cold"] == 5 and cfg["master"] == 1 and
            cfg["frame"] == 1470, "incompatible profiles")
    stages = runs[0]["STAGE"]
    require(not runs[1]["STAGE"] and len(stages) == 10 and
            {(x["case"], x["i"]) for x in stages} ==
            {(c, i) for c in ("cold", "reopen") for i in range(5)}, "invalid stage coverage")
    for x in stages:
        require((x["pulls"] > 0) == (x["case"] == "cold"), "unexpected network use")
    samples = [row for r in runs for row in r["SAMPLE"]]
    totals = [r["TOTAL"][0] for r in runs]
    groups = defaultdict(list)
    for row in samples:
        key = row["node"], row["case"], row["bytes"]
        require(key in CASES and row["ops"] == CASES[key][1] and row["us"] > 0, str(row))
        groups[key].append(row)
    summary = []
    for key, (count, ops) in CASES.items():
        node, name, size = key
        rows = groups[key]
        require(sorted(r["i"] for r in rows) == list(range(count)), f"missing or duplicate {key}")
        values = sorted(r["us"] / ops for r in rows)
        rate = 1e6 / statistics.mean(values)
        result = dict(node=node, case=name, bytes=size, samples=count, ops_per_sample=ops,
                      mean_us=round(statistics.mean(values), 3))
        for p in (50, 95, 99, 100):
            result[f"p{p}_us" if p < 100 else "max_us"] = values[math.ceil(count*p/100)-1]
        result["ops_s"] = round(rate, 2)
        result["MiB_s"] = round(rate * size / 2**20, 4) if size else ""
        summary.append(result)

    for filename, rows in (("samples", samples), ("stages", stages),
                           ("nodes", totals), ("summary", summary)):
        write_csv(folder / f"{filename}.csv", rows)
    (folder / "profile.json").write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    lines = ["# WillOS 双 C61 基准结果", "",
             f"ESP-IDF {cfg['idf']}，信道 {cfg['channel']}，帧预算 {cfg['frame']} B，主节点 1。",
             f"两端结束标记和 {len(samples)} 条样本覆盖检查通过。", "",
             "|项目|节点|B/次|样本|均值 μs|P50 μs|P95 μs|P99 μs|最大 μs|MiB/s|",
             "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in summary:
        lines.append("|{case}|{node}|{bytes}|{samples}|{mean_us:.3f}|{p50_us:.3f}|"
                     "{p95_us:.3f}|{p99_us:.3f}|{max_us:.3f}|{MiB_s}|".format(**row))
    lines += ["", "move 节点为接收方。read、write 和 hot 使用批内单次均值。"
              "冷加载、重开及热调用各 5 组，P95 和 P99 均为样本最大值。", "",
              "## 冷加载阶段均值", ""]
    cold = [x for x in stages if x["case"] == "cold"]
    for k in FIELDS["STAGE"].split()[3:]:
        lines.append(f"- {k} = {statistics.mean(x[k] for x in cold):.2f}")
    lines += ["", "阶段可重叠，不能相加推算总延迟。open_us 在加载计时之外。", "",
              "## 全程网络和资源计数", ""]
    for row in totals:
        lines.append("- " + "，".join(f"{k}={v}" for k, v in row.items()))
    report = folder / "report.md"
    report.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    try:
        summarize(parser.parse_args().folder)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"INVALID: {error}\n")
