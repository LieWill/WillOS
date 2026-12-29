"""Check paired migration data against the dual-C61 capture and sparse counters."""
import argparse
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from report import read_capture, read_log, require, validate_links, write_csv


def analyze(folder):
    meta = read_capture(folder)
    require(meta["mode"] == "network", "migration probe requires network mode")
    runs = [read_log(folder / f"node{n}.log", n, meta["ready"][str(n)], meta["nonce"])
            for n in (1, 2)]
    phy = runs[0]["LINK"][0]["control_phy"]
    fast = phy in (72, 150)  # v2 integer 72 denotes nominal 72.2 Mbps.
    if fast:
        from bench_protocol import LINK_PROFILE
        expected = dict(LINK_PROFILE, control_phy=phy, data_phy=phy)
        for n, run in enumerate(runs, 1):
            require(run["LINK"][0] == dict(expected, node=n), "unexpected HT link")
    else:
        validate_links(runs)
    rows, summary = [], []
    for n, run in enumerate(runs, 1):
        t = run["TOTAL"][0]
        require(not any(run[k] for k in ("SAMPLE", "STAGE", "DMA")), "mixed suite")
        match_rate = "cb_rate_other" if fast else "cb_rate24"
        reject_rate = "cb_rate24" if fast else "cb_rate_other"
        require(t["tx"] == t[match_rate] and min(t["tx"], t["rx"]) >= 208 and
                not any(t[k] for k in ("pending", "cb_rate6", "cb_rate_unknown",
                                       reject_rate, "phy_changes")), "incomplete PHY evidence")
        print("node", n, {k: t[k] for k in ("tx", "rx", "retries", "mac_failed", "dropped",
                                           "auth_failed", "min_heap", "stack")})
        data = (folder / f"node{n}.log").read_bytes().splitlines()
        if fast:
            require([x for x in data if x.startswith(b"MIG_PHY ")] ==
                    [f"MIG_PHY mcs7_sgi={t['tx']}".encode()], "MCS7 callback mismatch")
            received = [x for x in data if x.startswith(b"MIG_RX ")]
            peer_tx = runs[2-n]["TOTAL"][0]["tx"]
            width = "ht40" if phy == 150 else "ht20"
            require(received == [f"MIG_RX {width}_sgi7={peer_tx}".encode()],
                    "peer TX and selected HT width / short GI receive counts differ")
        totals = [line for line in data if line.startswith(b"MIG_TOTAL ")]
        require(totals == [b"MIG_TOTAL sparse=52 saved=159328 received=52"], "sparse counts")
        records = [line for line in data if line.startswith(b"MIG ")]
        require(len(records) == 100, "missing samples")
        times = {"raw": [], "sparse": []}
        for i, line in enumerate(records):
            match = re.fullmatch(rb"MIG case=(raw|sparse) i=(\d+) us=(\d+) retry=(\d+)", line)
            require(match, "malformed migration sample")
            name = match[1].decode()
            index, us, retry = map(int, match.groups()[1:])
            expect = "sparse" if i % 4 in (1, 2) else "raw"
            require(index == i and name == expect and us > 0, "out-of-order A/B pair")
            times[name].append(us)
            rows.append(dict(target=n, case=name, pair=i//2, us=us, retry=retry))
        require(sum(r["retry"] for r in rows if r["target"] == n) <= t["retries"], "retry count")
        for name, values in times.items():
            group = sorted(values)
            result = dict(target=n, case=name, count=len(group), mean_us=statistics.mean(group),
                          median_us=statistics.median(group), p95_us=group[47], max_us=max(group),
                          retry=sum(r["retry"] for r in rows if r["target"] == n and r["case"] == name))
            summary.append(result)
            print(result)
        delta = [x-y for x, y in zip(times["raw"], times["sparse"])]
        print("wins", sum(x > 0 for x in delta), "median saving us", statistics.median(delta),
              "mean reduction %", 100 * sum(delta) / sum(times["raw"]))
    write_csv(folder / "migration.csv", rows)
    write_csv(folder / "migration-summary.csv", summary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    analyze(parser.parse_args().folder)
