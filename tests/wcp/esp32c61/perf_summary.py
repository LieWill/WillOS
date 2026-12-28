"""Read two captured serial logs. No simulated data or extrapolated percentiles."""
import csv
import math
from pathlib import Path
import statistics
import sys


def collect(paths):
    results = set()
    samples = {"fetch4": [], "fetch4096": [], "move_to_1": [], "move_to_2": []}
    for path in paths:
        for line in Path(path).read_text(errors="replace").splitlines():
            if "perf," not in line:
                continue
            fields = line[line.index("perf,"):].strip().split(",")
            if "FAIL" in fields:
                raise SystemExit(f"Firmware failure: {line}")
            if fields[1] == "result" and fields[3] == "PASS":
                results.add(fields[2])
            elif fields[1] in {"fetch", "move"}:
                key = ("fetch" if fields[1] == "fetch" else "move_to_") + fields[2]
                samples[key].append(int(fields[3]))
    if results != {"1", "2"} or [len(v) for v in samples.values()] != [10, 10, 5, 5]:
        raise SystemExit("Expected a single complete run with both boards passing")
    samples["move_both"] = samples["move_to_1"] + samples["move_to_2"]
    return samples


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("Usage: python perf_summary.py node1.log node2.log")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["operation", "samples", "mean_us", "median_us", "p95_us",
                  "max_us", "payload_KiB_per_s"])
    for key, values in collect(sys.argv[1:]).items():
        values.sort()
        n = len(values)
        size = 4 if key == "fetch4" else 4096
        out.writerow([key, n, round(statistics.mean(values), 2), statistics.median(values),
                      values[math.ceil(.95*n)-1], max(values),
                      round(size*n*1e6 / (1024*sum(values)), 2)])
