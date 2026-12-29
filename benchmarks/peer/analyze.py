"""Validate and summarize dual-C61 peer-page migration captures."""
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
            width = b"ht40" if phy == 150 else b"ht20"
            require(len(received) == 1 and
                    re.fullmatch(rb"MIG_RX " + width + rb"_sgi7=[1-9][0-9]*", received[0]),
                    "missing selected HT width / short GI receive evidence")
        totals = [line for line in data if line.startswith(b"PEER_TOTAL ")]
        require(len(totals) == 1, "missing peer counters")
        print("node", n, totals[0].decode())
        records = [line for line in data if line.startswith(b"MIG ")]
        require(len(records) == 100, "missing samples")
        values = []
        for i, line in enumerate(records):
            match = re.fullmatch(rb"MIG case=peer i=(\d+) us=(\d+) retry=(\d+)", line)
            require(match, "malformed peer sample")
            index, us, retry = map(int, match.groups())
            require(index == i and us > 0, "out-of-order sample")
            values.append(us)
            rows.append(dict(target=n, us=us, retry=retry))
        require(sum(r["retry"] for r in rows if r["target"] == n) <= t["retries"], "retry count")
        group = sorted(values)
        result = dict(target=n, count=len(group), mean_us=statistics.mean(group),
                      median_us=statistics.median(group), p95_us=group[94],
                      p99_us=group[98], max_us=group[-1],
                      retry=sum(r["retry"] for r in rows if r["target"] == n))
        summary.append(result)
        print(result)
    write_csv(folder / "peer.csv", rows)
    write_csv(folder / "peer-summary.csv", summary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    analyze(parser.parse_args().folder)
