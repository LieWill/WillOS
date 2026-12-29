"""Validate the dedicated paired snapshot probe, not the full v2 suite."""
import argparse
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from report import read_capture, read_log, require, validate_links, write_csv


def analyze(folder):
    meta = read_capture(folder)
    require(meta["mode"] == "network", "snapshot requires network mode")
    runs = [read_log(folder / f"node{n}.log", n, meta["ready"][str(n)], meta["nonce"])
            for n in (1, 2)]
    validate_links(runs)
    rows = []
    for n, run in enumerate(runs, 1):
        t = run["TOTAL"][0]
        require(not any(run[k] for k in ("SAMPLE", "STAGE", "DMA")), "mixed suite")
        require(t["tx"] == t["cb_rate24"] and min(t["tx"], t["rx"]) >= 208 and
                not any(t[k] for k in ("pending", "cb_rate6", "cb_rate_unknown",
                                       "cb_rate_other", "phy_changes")), "incomplete PHY evidence")
        print("node", n, {k: t[k] for k in ("tx", "rx", "retries", "mac_failed", "dropped",
                                           "auth_failed", "min_heap", "stack")})
        active = False
        for line in (folder / f"node{n}.log").read_bytes().splitlines():
            if line.startswith(b"BENCH_TOTAL "):
                active = True
            if line.startswith(b"BENCH_END "):
                active = False
            if not line.startswith(b"SNAP "):
                continue
            require(active and n == 1, "unexpected snapshot record")
            match = re.fullmatch(rb"SNAP case=(batch|vector) i=(\d+) us=(\d+) tx=(\d+) rx=(\d+) retry=(\d+)", line)
            require(match, "malformed snapshot record")
            name = match[1].decode()
            i, us, tx, rx, retry = map(int, match.groups()[1:])
            turn = len(rows)
            expect = "vector" if turn % 4 in (1, 2) else "batch"
            require(i == turn // 2 and name == expect and us > 0, "invalid ABBA pair")
            rows.append(dict(case=name, pair=i, us=us, tx=tx, rx=rx, retry=retry))
    require(len(rows) == 200, "incomplete capture")
    for key, total in (("tx", "tx"), ("rx", "rx"), ("retry", "retries")):
        require(sum(r[key] for r in rows) <= runs[0]["TOTAL"][0][total], "counter mismatch")
    groups = {}
    summary = []
    for name in ("batch", "vector"):
        group = [r for r in rows if r["case"] == name]
        groups[name] = [r["us"] for r in group]
        times = sorted(groups[name])
        result = dict(case=name, count=len(times), mean_us=statistics.mean(times),
                      median_us=statistics.median(times), p95_us=times[94], p99_us=times[98],
                      max_us=max(times), **{k: sum(r[k] for r in group) for k in ("tx", "rx", "retry")})
        summary.append(result)
        print(result)
    savings = [a-b for a, b in zip(groups["batch"], groups["vector"])]
    print("vector wins", sum(x > 0 for x in savings), "median paired saving us",
          statistics.median(savings), "mean reduction %", 100 * sum(savings) / sum(groups["batch"]))
    write_csv(folder / "snapshot.csv", rows)
    write_csv(folder / "snapshot-summary.csv", summary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    analyze(parser.parse_args().folder)
