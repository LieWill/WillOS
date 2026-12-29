"""Summarize paired ESP-NOW measurements. Keep raw signal fields in capture.json."""
import json
import re
import sys
from pathlib import Path


def parse(line):
    return {k: int(v, 16 if k in ("sig", "sig2") else 10)
            for k, v in re.findall(r"(\w+)=(-?[0-9a-f]+)\b", line)}


def summarize(folder):
    data = json.loads((folder / "capture.json").read_text())
    if data["error"] or len(data["rounds"]) != 2:
        raise ValueError("Incomplete sweep")
    print("Mbps,tx,rx,mac_fail,rate_mismatch,rx_changes,goodput_Mbps,worst_burst_p95_us,max_us")
    for i, speed in enumerate((24, 54, 72.2, 114.7, 150)):
        if not any(run["index"] == i for sweep in data["rounds"] for run in sweep):
            continue
        pairs = [(parse(d["tx"]), parse(d["rx"])) for sweep in data["rounds"]
                 for run in sweep if run["index"] == i for d in run["directions"]]
        if len(pairs) != 4:
            print(f"{speed},incomplete")
            continue
        if any(a["slot"] != i or b["slot"] != i or a["n"] != 256 for a, b in pairs):
            raise ValueError("Unpaired measurements")
        tx, rx = zip(*pairs)
        received = sum(s["n"] for s in rx)
        print(speed, sum(s["n"] for s in tx), received, sum(s["fail"] for s in tx),
              sum(s["mismatch"] for s in tx), sum(s["changes"] for s in rx),
              round(1470 * 8 * received / sum(s["us"] for s in tx), 3),
              max(s["p95"] for s in tx), max(s["max"] for s in tx), sep=",")


if __name__ == "__main__":
    summarize(Path(sys.argv[1]))
