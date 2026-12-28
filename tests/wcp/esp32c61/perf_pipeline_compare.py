#!/usr/bin/env python3
"""Offline summary of paired WCODE serial/pipeline code-only probe.

Input logs stay private; output is allowlisted numeric aggregates. Nearest-rank
P95 for five observations is the maximum, not a robust tail estimate.
"""
import argparse
import csv
import math
from pathlib import Path
import statistics
import sys

MODES = ("serial", "pipeline")
STAGES = ("pull", "erase", "write", "verify", "commit", "map")
PIPE = ("wait_us", "window_us", "pages", "fallbacks", "radio_wait_us",
        "setup_us", "internal", "psram", "largest_internal", "loader_stack")
NET = ("tx", "rx", "retries", "fragment_retries", "fast_retries", "busy",
       "rx_dropped", "mac_failed", "q0", "q1", "q2")
CODE = ("open_us", "load_us", "bytes", "downloads", "flash_hits", "recovered",
        "writes", "erases")
MANDATORY = ("cold", "reopen", "radio", "hot", "pipeline", "code_stages", "code_net")


def kv(fields):
    return {key: int(value) for key, value in
            (f.split("=", 1) for f in fields if "=" in f)}


def parse(text):
    role, passed, active = None, False, None
    rounds = {}
    for line in text.splitlines():
        if "perf," not in line:
            continue
        r = line[line.index("perf,"):].strip().split(",")
        event = r[1]
        if "FAIL" in r or event == "acquire_error":
            raise ValueError("firmware failed")
        if event == "start":
            if role is not None:
                raise ValueError("duplicate start")
            role = int(r[2])
        elif event == "result":
            if passed or role != int(r[2]) or r[3] != "PASS" or kv(r[4:]).get("reason") != 0:
                raise ValueError("invalid result")
            passed = True
        elif event == "code_mode":
            active = (r[2], kv(r[3:])["iteration"])
            if active[0] not in MODES or active in rounds or passed:
                raise ValueError("invalid or duplicate mode/iteration")
            rounds[active] = {}
        elif event in ("code", "code_stages", "radio", "pipeline", "code_net", "hot"):
            if active is None or passed:
                raise ValueError("measurement outside round")
            key = r[2] if event == "code" else event
            if key not in MANDATORY or key in rounds[active]:
                raise ValueError("unknown or duplicate measurement")
            rounds[active][key] = kv(r[3:] if event == "code" else r[2:])
    if role not in (1, 2) or not passed:
        raise ValueError("missing dual-board PASS record")
    if role == 2 and rounds:
        raise ValueError("provider unexpectedly emitted consumer measurements")
    if role == 1:
        expected = {(mode, i) for mode in MODES for i in range(5)}
        if set(rounds) != expected:
            raise ValueError("expected five paired iterations")
        for (mode, _), row in rounds.items():
            if not set(MANDATORY) <= row.keys():
                raise ValueError("missing measurement record")
            cold, warm = row["cold"], row["reopen"]
            for code in (cold, warm):
                if not {"open_us", "load_us", "bytes", "downloads", "flash_hits",
                        "recovered", "writes"} <= code.keys():
                    raise ValueError("missing code correctness fields")
            if (cold["bytes"], cold["downloads"], cold["flash_hits"], cold["recovered"]) != (65536, 1, 0, 0):
                raise ValueError("invalid cold load result")
            if (warm["bytes"], warm["downloads"], warm["flash_hits"], warm["recovered"], warm["writes"]) != (0, 0, 1, 1, 0):
                raise ValueError("invalid warm load result")
            if (row["hot"].get("calls"), row["hot"].get("hits")) != (1000, 1000):
                raise ValueError("hot function probe invalid")
            radio = row["radio"]
            if radio.get("pulls") != 9 or "us" not in radio:
                raise ValueError("expected nine remote pulls")
            if "batch" in radio and math.ceil(65536 / radio["batch"]) != 9:
                raise ValueError("invalid pull size")
            pipe = row["pipeline"]
            actual = (pipe.get("pages"), pipe.get("fallbacks"))
            if mode == "serial" and actual != (0, 0):
                raise ValueError("serial run used pipeline")
            if mode == "pipeline" and actual not in ((1, 0), (0, 1)):
                raise ValueError("ambiguous pipeline/fallback state")
    return role, rounds


def metric_values(row):
    result = {}

    def fields(section, keys, prefix, unit):
        for key in keys:
            if key in row[section]:
                result[(prefix + "." + key, unit(key))] = row[section][key]

    for section in ("cold", "reopen"):
        fields(section, CODE, "code." + section,
               lambda key: "us" if key.endswith("_us") else ("bytes" if key == "bytes" else "count"))
        a = row[section]
        result[("code." + section + ".open_plus_load", "us")] = a["open_us"] + a["load_us"]
    fields("code_stages", STAGES, "stage", lambda _: "us")
    fields("radio", ("pulls", "us", "batch"), "radio",
           lambda key: {"pulls": "count", "us": "us", "batch": "bytes"}[key])
    fields("pipeline", PIPE, "pipeline",
           lambda key: "us" if key.endswith("_us") else
           ("count" if key in ("pages", "fallbacks") else "bytes"))
    fields("code_net", NET, "network", lambda key: "ms" if key in ("q0", "q1", "q2") else "count")
    fields("hot", ("calls", "hits", "us"), "hot", lambda key: "us" if key == "us" else "count")
    if "us" in row["hot"]:
        result[("hot.latency", "us_per_call")] = row["hot"]["us"] / row["hot"]["calls"]
    return result


def summary(rounds):
    serial, pipeline, fallback = {}, {}, {}
    for (mode, i), row in rounds.items():
        group = (serial if mode == "serial" else
                 pipeline if row["pipeline"]["fallbacks"] == 0 else fallback)
        group[i] = metric_values(row)
    both = sorted(serial.keys() & pipeline.keys())
    schema = {name: dict.fromkeys(fields, 1) for name, fields in (
        ("cold", CODE), ("reopen", CODE), ("code_stages", STAGES),
        ("pipeline", PIPE), ("code_net", NET), ("radio", ("pulls", "us", "batch")),
        ("hot", ("calls", "hits", "us")),
    )}
    keys = sorted(metric_values(schema))
    for key in keys:
        for label, group, expected in (("serial", serial, 5), ("pipeline", pipeline, 5),
                                       ("fallback", fallback, len(fallback))):
            if label == "fallback" and not fallback:
                continue
            yield record(label, key, [r[key] for r in group.values() if key in r], expected)
        delta = [pipeline[i][key] - serial[i][key] for i in both
                 if key in pipeline[i] and key in serial[i]]
        yield record("paired_pipeline_minus_serial", key, delta, 5)


def record(label, key, samples, expected):
    v = sorted(samples)
    n = len(v)
    if not n:
        return (label, *key, n, expected, expected, "", "", "", "", "")
    p95 = v[math.ceil(.95 * n) - 1]
    return (label, *key, n, expected, expected-n, round(statistics.mean(v), 3),
            round(statistics.median(v), 3), round(p95, 3),
            round(v[-1], 3), round(sum(v), 3))


HEADER = ("mode", "metric", "unit", "n", "expected", "missing", "mean",
          "median", "p95_nearest_rank", "max", "sum")


def self_test():
    rows = ["perf,start,1"]
    for i in range(5):
        for mode in MODES:
            pipeline = mode == "pipeline"
            fallback = pipeline and i == 4
            rows.extend([
                f"perf,code_mode,{mode},iteration={i}",
                f"perf,code,cold,open_us=10,load_us={100+i-(20 if pipeline else 0)},bytes=65536,downloads=1,flash_hits=0,recovered=0,writes=8,erases=1",
                "perf,code_stages,pull=30,erase=10,write=20,verify=5,commit=2,map=1",
                "perf,radio,pulls=9,us=30,batch=7512",
                f"perf,pipeline,wait_us=9,pages={int(pipeline and not fallback)},fallbacks={int(fallback)}",
                "perf,code_net,tx=99,retries=0",
                "perf,code,reopen,open_us=10,load_us=25,bytes=0,downloads=0,flash_hits=1,recovered=1,writes=0,erases=0",
                "perf,hot,calls=1000,us=5000,hits=1000",
            ])
    rows.append("perf,result,1,PASS,reason=0")
    role, rounds = parse("\n".join(rows))
    assert role == 1 and len(rounds) == 10
    assert parse("perf,start,2\nperf,result,2,PASS,reason=0")[0] == 2
    stats = {r[:3]: r for r in summary(rounds)}
    k = ("paired_pipeline_minus_serial", "code.cold.load_us", "us")
    assert stats[k][3:8] == (4, 5, 1, -20.0, -20.0)
    assert stats[("fallback", "code.cold.load_us", "us")][3] == 1
    assert stats[("serial", "pipeline.window_us", "us")][3:6] == (0, 5, 5)
    for bad in ("pulls=8", "hits=999"):
        invalid = "\n".join(rows).replace("pulls=9" if bad.startswith("pulls") else "hits=1000", bad, 1)
        try:
            parse(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("invalid sample accepted")
    print("PASS: synthetic paired, fallback/missing accounting, and invalid fixture checks")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("logs", nargs="*")
    p.add_argument("--format", choices=("csv", "markdown"), default="csv")
    p.add_argument("--self-test", action="store_true")
    args = p.parse_args()
    if args.self_test:
        self_test()
        return
    if len(args.logs) != 2:
        p.error("provide the two raw serial logs")
    try:
        parsed = dict(parse(Path(path).read_text(encoding="utf-8", errors="replace")) for path in args.logs)
        if set(parsed) != {1, 2}:
            raise ValueError("need exactly one consumer and one provider PASS")
        rows = list(summary(parsed[1]))
    except (ValueError, IndexError, KeyError, OSError) as exc:
        p.error(str(exc))
    if args.format == "csv":
        w = csv.writer(sys.stdout, lineterminator="\n")
        w.writerow(HEADER)
        w.writerows(rows)
    else:
        print("| " + " | ".join(HEADER) + " |")
        print("| " + " | ".join(["---"] * len(HEADER)) + " |")
        for row in rows:
            print("| " + " | ".join(str(x) if x != "" else "—" for x in row) + " |")


if __name__ == "__main__":
    main()
