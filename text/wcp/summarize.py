"""Summarize sample rows captured from one WCP benchmark run."""
import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path


def summarize(path: Path, seconds: float) -> int:
    groups = defaultdict(list)
    with path.open(encoding="utf-8", errors="replace") as log:
        for index, row in enumerate(csv.reader(log), 1):
            if not row or row[0].strip() != "sample":
                continue
            if len(row) != 8 or row[7] not in ("ok", "timeout"):
                raise ValueError(f"invalid sample row at line {index}")
            payload, rtt = int(row[5]), int(row[6])
            if payload <= 0 or rtt < 0:
                raise ValueError(f"invalid payload or RTT at line {index}")
            groups[tuple(row[1:4])].append((payload, rtt, row[7] == "ok"))
    if not groups:
        raise ValueError("no sample rows found")

    print("mode,src,dst,total,ok,loss_pct,payload_bytes_per_second,"
          "rtt_mean_ms,p50_ms,p95_ms,p99_ms,max_ms")
    for (mode, src, dst), samples in sorted(groups.items()):
        rtts = sorted(rtt for _, rtt, ok in samples if ok)
        goodput = sum(payload for payload, _, ok in samples if ok) / seconds
        loss = 100 * (len(samples) - len(rtts)) / len(samples)
        if rtts:
            percentiles = [rtts[math.ceil(len(rtts) * p) - 1] for p in (0.50, 0.95, 0.99)]
            timing = f"{sum(rtts) / len(rtts):.2f},{','.join(map(str, percentiles))},{rtts[-1]}"
        else:
            timing = ",,,,"
        print(f"{mode},{src},{dst},{len(samples)},{len(rtts)},{loss:.2f},{goodput:.2f},{timing}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--seconds", type=float, required=True)
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or args.seconds <= 0:
        parser.error("--seconds must be finite and positive")
    try:
        return summarize(args.log, args.seconds)
    except (OSError, ValueError) as err:
        parser.error(str(err))


if __name__ == "__main__":
    raise SystemExit(main())
