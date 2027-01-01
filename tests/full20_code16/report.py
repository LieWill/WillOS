#!/usr/bin/env python3
"""Validate and summarize a complete WillOS dual-C61 v2 capture."""
import argparse
import csv
import hashlib
import json
import math
import re
import statistics
from collections import defaultdict
from datetime import datetime
from pathlib import Path

from bench_protocol import (FIELDS, LINK_PROFILE, VERSION, hex_id, parse_record,
                            require, validate_ready_pair)

# node, operation, bytes per operation -> samples, operations per sample
NETWORK_CASES = {}
FLASH_CASES = {
    (1, "cold", 16384): (3, 1), (1, "reopen", 16384): (3, 1),
    (1, "hot", 0): (3, 1000),
}
CASES = {**NETWORK_CASES, **FLASH_CASES}


def read_capture(folder):
    path = folder / "capture.json"
    require(path.is_file(), "capture.json required; v1 runs are historical, not v2 evidence")
    meta = json.loads(path.read_text(encoding="utf-8"))
    require(isinstance(meta, dict) and meta.get("schema_version") == VERSION and
            meta.get("error") is None and meta.get("run") is True, "failed or unarmed capture")
    require(hex_id(meta.get("nonce"), 32) and hex_id(meta.get("expected_source"), 40),
            "missing or invalid capture nonce/source")
    require(meta.get("mode") in ("network", "full"), "invalid capture mode")
    require(meta.get("allow_flash") is True and not meta.get("check_only"), "invalid Flash permission")
    require(meta.get("ready_gate")=={"geometry":["1","2"],"manual":["1","2"]},"missing pre-RUN hardware gates")
    # Older private captures predate explicit role/scratch metadata. Their
    # actual role and exact write bounds are still checked independently against
    # the matched READY/BEGIN/RUN logs and the immutable fixture protocol below.
    if "roles" in meta:
        require(meta["roles"]=={"1":"requester","2":"provider"}, "wrong logical roles")
    if "scratch_write_scope" in meta:
        require(meta["scratch_write_scope"]=={"node":1,"start":0x502000,"end_exclusive":0x524000,
            "max_erase_sectors":22,"max_program_bytes":74412},"wrong scratch bounds")
    require(set(meta["physical"]) == {"1", "2"} and set(meta["physical"].values()) == {"A", "B"},
            "invalid physical pairing")
    require(set(meta["ports"]) == {"1", "2"} and
            len(set(meta["ports"].values())) == 2 and all(meta["ports"].values()),
            "invalid capture ports")
    require(type(meta["baud"]) is int and meta["baud"] > 0 and
            type(meta["timeout_seconds"]) in (int, float) and
            math.isfinite(meta["timeout_seconds"]) and meta["timeout_seconds"] > 0 and
            type(meta["reset"]) is bool and type(meta["usb_reset"]) is bool and
            not (meta["reset"] and meta["usb_reset"]), "invalid capture parameters")
    stamps = [datetime.fromisoformat(meta[k]) for k in ("started_at", "armed_at", "finished_at")]
    require(all(t.tzinfo is not None for t in stamps) and stamps[0] <= stamps[1] <= stamps[2],
            "invalid capture timestamps")
    require(set(meta["nodes"]) == {"1", "2"} and
            all(meta["nodes"][n] == {"status": "pass"} for n in ("1", "2")), "failed capture")
    validate_ready_pair(meta["ready"], meta["expected_source"], meta["mode"])
    require(set(meta["logs_sha256"]) == {"1", "2"}, "missing raw log digests")
    for n in ("1", "2"):
        digest = hashlib.sha256((folder / f"node{n}.log").read_bytes()).hexdigest()
        require(meta["logs_sha256"][n] == digest, f"node{n} raw log changed")
    return meta


def read_log(path, node, ready, nonce):
    data = defaultdict(list)
    for number, line in enumerate(path.read_bytes().split(b"\n"), 1):
        if not line.startswith(b"BENCH_"):
            continue
        record = parse_record(line.rstrip(b"\r").decode("utf-8"), f"{path}:{number}")
        if record is None:
            continue
        tag, row = record
        where = f"{path}:{number}"
        require(row["node"] == node, f"{where}: wrong node")
        require(not data["END"], f"{where}: record after END")
        if tag == "READY":
            require(not data["BEGIN"] and row == ready, f"{where}: unexpected READY")
        elif tag == "BEGIN":
            require(data["READY"] and not data["BEGIN"] and row.pop("nonce") == nonce and
                    row == ready, f"{where}: unexpected BEGIN")
            row["nonce"] = nonce
        else:
            require(data["BEGIN"], f"{where}: record before BEGIN")
            if tag == "LINK":
                require(not data["LINK"] and not data["STAGE"] and not data["DMA"] and not data["TOTAL"],
                        f"{where}: duplicate or late LINK")
            elif tag in ("STAGE", "DMA", "TOTAL"):
                require(data["LINK"] and not data["TOTAL"], f"{where}: unexpected {tag}")
            else:
                require(data["TOTAL"], f"{where}: record before TOTAL")
        if tag == "END":
            require(row["nonce"] == nonce and row["status"] == "PASS" and row["reason"] == 0,
                    f"{where}: invalid END")
        data[tag].append(row)
    for tag in ("BEGIN", "LINK", "TOTAL", "END"):
        require(len(data[tag]) == 1, f"{path}: expected one {tag}")
    require(data["READY"], f"{path}: expected READY")
    return data


def validate_links(runs, phy):
    rate={"54":54,"mcs7":72}[phy]
    expected=dict(LINK_PROFILE,control_phy=rate,data_phy=rate)
    for run in runs:
        link = {k: v for k, v in run["LINK"][0].items() if k != "node"}
        require(link == expected, "unexpected measured LINK geometry, PHY or policy")
    return expected


def validate_totals(totals, samples, mode):
    require(all(t["credit_timing"] in (0, 1) and t["avoid_tracking"] in (0, 1) for t in totals) and
            totals[0]["credit_timing"] == totals[1]["credit_timing"] and
            totals[0]["avoid_tracking"] == totals[1]["avoid_tracking"], "incompatible telemetry support")
    # Fetch and RPC are serial, explicit remote operations: each measured
    # operation necessarily submits at least one frame in each direction.
    min_remote_frames = sum(r["ops"] for r in samples if r["case"] in {"fetch", "rpc", "apply"})
    for total in totals:
        n = total["node"]
        require(total["tx"] > 0 and total["rx"] > 0 and total["cb_rate_other"] > 0,
                f"node{n}: missing network activity")
        require(total["cb_rate6"] == total["cb_rate24"] == total["cb_rate_unknown"] == 0 and
                total["pending"] == 0 and total["cb_rate_other"] == total["tx"],
                f"node{n}: incomplete MAC rate evidence")
        require(total["phy_changes"] == total["phy_drain_wait_us"] == total["phy_drain_busy"] == 0,
                f"node{n}: unexpected PHY switching/drain")
        require(total["feedback_late"] == total["feedback_late_ack"] + total["feedback_late_window"] and
                total["feedback_matched"] >= total["feedback_late"],
                f"node{n}: invalid late-feedback counters")
        require(total["credit_timing"] or (total["ctrl_wait_ms"] == total["data_wait_ms"] == 0),
                f"node{n}: unavailable credit timing must be zero")
        require(total["avoid_tracking"] or total["avoided"] == 0,
                f"node{n}: unavailable avoid tracking must be zero")
        # WCP retry attempts can fail without a successful SDK TX submission.
        require(total["fast"] <= total["retries"] and
                total["fragment"] <= total["retries"] and total["mac_failed"] <= total["tx"],
                f"node{n}: invalid network counter relationship")
        # Independent endpoint snapshots cannot prove exact cross-node balance.
        # The minimum is a workload-derived bound, not an assumed RF success rate.
        require(total["rx"] >= min_remote_frames and total["tx"] >= min_remote_frames,
                f"node{n}: implausible activity for completed workload")
        require(total["min_heap"] > 0 and total["largest"] > 0 and total["min_psram"] > 0 and
                total["stack"] > 0, f"node{n}: missing resource measures")
        require((total["loader_stack"] > 0) == (n == 1), f"node{n}: missing loader stack scope")
        measured = [r for r in samples if r["node"] == n and r["case"] in {"fetch", "move", "apply"}]
        for key, counter in (("retry", "retries"), ("fast", "fast"), ("mac_fail", "mac_failed")):
            require(sum(r[key] for r in measured) <= total[counter],
                    f"node{n}: sample {key} exceeds total")
        for row in samples:
            if row["node"] != n:
                continue
            if row["case"] not in {"fetch", "move", "apply"}:
                require(not any(row[k] for k in ("retry", "fast", "mac_fail", "busy", "queue_ms")),
                        f"node{n}: out-of-scope sample counters")
            else:
                require(row["fast"] <= row["retry"], f"node{n}: invalid sample retries")


def validate_stages(runs, mode):
    stages = runs[0]["STAGE"]
    expect = {(c, i) for c in ("cold", "reopen") for i in range(3)} if mode == "full" else set()
    require(not runs[1]["STAGE"] and len(stages) == len(expect) and
            {(x["case"], x["i"]) for x in stages} == expect, "invalid stage coverage")
    for x in stages:
        require(x["open_us"] > 0 and x["verify_us"] > 0 and x["map_us"] > 0,
                "missing Flash stage timings")
        if x["case"] == "cold":
            require(x["pulls"] == 3 and x["radio_us"] > 0 and
                    0 < x["wait_us"] <= x["radio_us"] and x["write_us"] > 0 and
                    x["commit_us"] > 0 and x["internal"] + x["external"] == 16384,
                    "invalid cold-load accounting")
        else:
            # Local reopen must not touch the network or mutate the data/index.
            no_work = ("pulls", "radio_us", "wait_us", "erase_us", "write_us", "commit_us",
                       "pipeline", "fallback", "bounce", "bounce_fallback", "sectors",
                       "internal", "external")
            require(all(x[k] == 0 for k in no_work), "offline reopen did network/Flash work")
    return stages


def validate_dma(runs, stages, mode):
    """Optional measured extension; older v2 captures have no DMA evidence."""
    dma = runs[0]["DMA"]
    require(not runs[1]["DMA"], "DMA stats must be from loader node")
    if not dma:
        return [], None
    require(mode == "full" and sorted(row["i"] for row in dma) == list(range(3)),
            "invalid DMA stage coverage")
    settings = {row["configured"] for row in dma}
    require(len(settings) == 1 and settings <= {0, 1}, "inconsistent DMA configuration")
    configured = bool(next(iter(settings)))
    cold = {row["i"]: row for row in stages if row["case"] == "cold"}
    for row in dma:
        if not configured:
            require(not any(row[k] for k in FIELDS["DMA"].split()[3:]),
                    "activity reported with DMA disabled")
            continue
        require(row["completed"] == row["submitted"] and row["timeouts"] == 0,
                "completed cold load has unfinished or timed out DMA")
        require(row["eligible"] in (0, 1) and (not row["submitted"] or row["eligible"] == 1),
                "DMA used without eligible per-install driver")
        require(bool(row["completed"]) == bool(row["bytes"]), "missing DMA transfer accounting")
        require(row["bytes"] + row["fallback_bytes"] == cold[row["i"]]["bounce"],
                "DMA/CPU bounce bytes disagree with stage accounting")
    return dma, configured


def write_csv(path, rows, fields=None):
    with path.open("w", newline="", encoding="utf-8") as out:
        writer = csv.DictWriter(out, fieldnames=fields or list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def validate_experiment(folder,runs,meta):
    require(meta["phy"]=="mcs7" and meta["scratch"]=="Y" and meta["mode"]=="full","wrong permitted run")
    # Serial names are operator-local and are not an authority to write.
    # Firmware role/identity and the independently verified pre-RUN gates
    # bind requester=1/provider=2; CODE16_RUN confirms the exact hard budget.
    peer=[]
    for n in (1,2):
        lines=(folder/f"node{n}.log").read_bytes().splitlines()
        def matching(prefix):return [x.decode("utf-8") for x in lines if x.startswith(prefix)]
        run=f"CODE16_RUN role={n} phy_selector=6 write_min={0x502000 if n==1 else 0:08x} write_end={0x524000 if n==1 else 0:08x} erase_max={22 if n==1 else 0} program_max={74412 if n==1 else 0}"
        require(matching(b"CODE16_RUN ")==[run],"write limits differ")
        geom=matching(b"MMU_GEOMETRY ")
        require(len(geom)==1 and "config=16384 hardware=16384 entries=512 phys_pages=512" in geom[0],"actual MMU missing")
        phy=matching(b"CODE_PHY ")
        require(len(phy)==1,"missing actual PHY")
        m=re.fullmatch(r"CODE_PHY width=20 cb_mcs7_sgi=(\d+) rx_ht20_sgi7=(\d+) rx_ht40_sgi7=(\d+)",phy[0])
        require(m is not None,"bad PHY")
        tx,rx,wide=map(int,m.groups())
        require(tx==runs[n-1]["TOTAL"][0]["tx"] and rx>0 and wide==0,"PHY mismatch")
        pts=matching(b"PEER_TOTAL ");require(len(pts)==1,"missing custody state")
        d={k:int(v) for k,v in (x.split("=") for x in pts[0].split()[1:])}
        require(not any(d[k] for k in ("waiting","frozen","quarantined")),"unclosed custody")
        peer.append(d)
        budget=matching(b"HIST_SCRATCH ")
        require(budget==[f"HIST_SCRATCH node={n} start=00500000 length=100000 erase_sectors={22 if n==1 else 0} program_bytes={74412 if n==1 else 0}"],"budget differs")
        if n==1:
            cold=matching(b"MMU_COLD_PROOF ")
            require(cold==[f"MMU_COLD_PROOF i={i} downloads=1 bytes=16380 pulls=3 flash_hits=0 PASS" for i in range(3)],"cold proof incomplete")
            prep=matching(b"MMU_COLD_PREP ")
            require(len(prep)==3,"missing cold prep")
            reads=matching(b"CODE_READONLY ")
            require(len(reads)==3 and all(re.fullmatch(r"CODE_READONLY i="+str(i)+r" erases=\d+ program=\d+ PASS",x) for i,x in enumerate(reads)),"missing read-only reopen/hot evidence")
            maps=matching(b"MMU_MAP ");require(len(maps)==6,"missing mapped pages")
            seen=set()
            for line in maps:
                m=re.fullmatch(r"MMU_MAP case=(cold|reopen) i=(\d+) va=([0-9a-f]+) pa=([0-9a-f]+) page=16384 table=(\d+) PASS",line)
                require(m is not None,"bad mapping")
                case,i,va,pa,_=m.groups();pa=int(pa,16)
                require(int(va,16)==0x42780000 and 0x510000<=pa<0x51c000 and pa%16384==0,"mapping outside three permitted payload slots")
                seen.add((case,int(i)))
            require(seen=={(c,i) for c in ("cold","reopen") for i in range(3)},"duplicate mapped sample")
    require(peer[0]["taken"]==peer[1]["published"] and peer[1]["taken"]==peer[0]["published"],"receipt count mismatch")

def summarize(folder):
    # Validate everything before writing deliverables; v1 or malformed runs
    # cannot be silently upgraded or partially summarized.
    meta = read_capture(folder)
    runs = [read_log(folder / f"node{n}.log", n, meta["ready"][str(n)], meta["nonce"])
            for n in (1, 2)]
    cfg = validate_ready_pair(meta["ready"], meta["expected_source"], meta["mode"])
    cfg["nonce"] = meta["nonce"]
    cfg["apps"] = {str(n): meta["ready"][str(n)]["app"] for n in (1, 2)}
    cfg["physical"] = meta["physical"]
    cfg["link"] = validate_links(runs,meta["phy"])
    validate_experiment(folder,runs,meta)
    stages = validate_stages(runs, cfg["mode"])
    dma, dma_configured = validate_dma(runs, stages, cfg["mode"])
    # None means the run contains no measured DMA stage records (historical
    # firmware, or network mode). A configured run can still use CPU fallback.
    cfg["wcode_dma_configured"] = dma_configured
    samples = [row for r in runs for row in r["SAMPLE"]]
    totals = [r["TOTAL"][0] for r in runs]
    cases = CASES if cfg["mode"] == "full" else NETWORK_CASES
    groups = defaultdict(list)
    for row in samples:
        key = row["node"], row["case"], row["bytes"]
        require(key in cases and row["ops"] == cases[key][1] and row["us"] > 0, str(row))
        groups[key].append(row)
    summary = []
    for key, (count, ops) in cases.items():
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
    validate_totals(totals, samples, cfg["mode"])

    for filename, rows, fields in (("samples", samples, FIELDS["SAMPLE"].split()),
                                   ("stages", stages, FIELDS["STAGE"].split()),
                                   ("dma", dma, FIELDS["DMA"].split()),
                                   ("nodes", totals, FIELDS["TOTAL"].split()),
                                   ("summary", summary, None)):
        write_csv(folder / f"{filename}.csv", rows, fields)
    (folder / "profile.json").write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    lines = ["# WillOS 双 C61 基准结果 v2", "",
             f"Source={cfg['source']}；nonce={cfg['nonce']}；{cfg['mode']}。",
             f"ESP-IDF {cfg['idf']}；信道 {cfg['channel']}；协商帧预算 {cfg['link']['frame']} B；"
             "SDK 回调及RX元数据显示所选固定20 MHz PHY（非空口抓包）。",
             f"双端身份、运行参数、MAC回调和 {len(samples)} 条样本检查通过。", "",
             "|项目|节点|B/次|样本|均值 μs|P50 μs|P95 μs|P99 μs|最大 μs|MiB/s|",
             "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in summary:
        lines.append("|{case}|{node}|{bytes}|{samples}|{mean_us:.3f}|{p50_us:.3f}|"
                     "{p95_us:.3f}|{p99_us:.3f}|{max_us:.3f}|{MiB_s}|".format(**row))
    lines += ["", "move 节点为接收方。read、write 和 hot 使用批内单次均值。"]
    if stages:
        lines += ["冷加载、重开及热调用各 3 组，P95 和 P99 均为样本最大值。", "",
                  "## 冷加载阶段均值", ""]
        cold = [x for x in stages if x["case"] == "cold"]
        for k in FIELDS["STAGE"].split()[3:]:
            lines.append(f"- {k} = {statistics.mean(x[k] for x in cold):.2f}")
        lines += ["", "阶段可重叠，不能相加推算总延迟。open_us 在加载计时之外。"]
        if dma_configured is None:
            lines += ["", "本轮未采集 DMA 搬运指标，不能据此认定启用、关闭或零回退。"]
        else:
            lines += ["", "## WCODE DMA（三次冷加载合计）", "",
                      f"编译配置：{'启用' if dma_configured else '关闭'}。"
                      "完成的DMA字节与CPU回退字节分别实测；不代表 Flash 编程使用 DMA。"]
            for k in FIELDS["DMA"].split()[3:]:
                lines.append(f"- {k} = {sum(x[k] for x in dma)}")
    else:
        lines += ["本轮 network 模式不执行代码 Flash 冷加载、重开或热调用。"]
    lines += ["", "## 全程网络和资源计数", "",
              "feedback_late 仅为可匹配到 ACK/WINDOW 的严格迟派发事件；"
              "PHY 回调字段不代表每一次 RF 重发的速率。credit_timing/avoid_tracking=0 表示该版本没有此计数能力，对应 0 不是实测零。"]
    lines += ["- " + "，".join(f"{k}={v}" for k, v in row.items()) for row in totals]
    report = folder / "report.md"
    report.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    try:
        summarize(parser.parse_args().folder)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"INVALID: {error}\n")
