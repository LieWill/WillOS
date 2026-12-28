#!/usr/bin/env python3
"""Summarize bounded offline Flash A/B or paired WCODE-IO A/B (v1).

Retains failures/missing measurements, never publishes raw boots/identities.
Means, median and max are descriptive; P95 nearest rank at n<=5 is max.
Provider window begins on accepted first pull and stops on accepted last
pull, so not an end-to-end or total on-air count; never subtract clocks
between roles. Program calls are backend calls, not chip commands.
"""
import argparse
from collections import defaultdict
import csv
import math
from pathlib import Path
import statistics

FLASH = (
    "quantum", "bounce", "wall_us", "prepare_us", "program_calls",
    "program_bytes", "program_us", "internal_bytes", "external_bytes",
    "unknown_bytes", "bounce_bytes", "bounce_fallbacks", "erase_calls",
    "erase_us", "preerase_units", "preerase_us", "prepared", "used",
    "discarded", "failed", "verify_us", "commit_us", "min_internal",
    "largest_internal", "min_psram", "stack",
)
LOADER = ("owner_calls", "owner_gap_lifetime_ms", "commit_us",
          "queue_peak_lifetime_p0", "queue_max_lifetime_p0_ms",
          "poisoned_pages", "pressure_reasons", "internal_at_end",
          "largest_internal_end")
PROVIDER = ("local_elapsed_ms", "tx", "rx", "retries", "fragment_retries",
            "fast_retries", "busy", "rx_dropped", "mac_failed", "q0", "q1",
            "q2", "owner_calls", "owner_gap_lifetime_ms", "commit_us",
            "min_internal", "largest_internal_end", "min_psram", "pulls", "bytes")
LEGACY = {
    "cold": ("open_us", "load_us", "bytes", "downloads", "flash_hits", "recovered", "writes", "erases"),
    "reopen": ("open_us", "load_us", "bytes", "downloads", "flash_hits", "recovered", "writes", "erases"),
    "hot": ("calls", "us", "hits"),
    "radio": ("pulls", "us", "batch"),
    "code_stages": ("pull", "erase", "write", "verify", "commit", "map"),
    "code_net": ("tx", "rx", "retries", "fragment_retries", "fast_retries", "busy",
                 "rx_dropped", "mac_failed", "q0", "q1", "q2"),
    "pipeline": ("wait_us", "window_us", "pages", "fallbacks", "radio_wait_us",
                 "setup_us", "internal", "psram", "largest_internal", "loader_stack"),
}


def kv(fields):
    return dict((k, int(v)) for k, v in
                (item.split("=", 1) for item in fields if "=" in item))


def metric(row, prefix, fields, d):
    for k in fields:
        if k in d:
            row[prefix+"."+k] = d[k]


def parse(text):
    role = None
    passed = False
    failures = []
    rows = {}
    legacy = {}
    provider = {}
    mixed = {}
    active = None
    overflow = None
    for line in text.splitlines():
        match = next((x for x in ("will_flash_v1,", "will_perf_v1,", "perf,") if x in line), None)
        if match is None:
            continue
        a = line[line.index(match):].split(",")
        prefix, typ = a[:2]
        if prefix == "perf" and typ == "start":
            if role is not None: failures.append("multiple_start")
            role = int(a[2])
        elif prefix == "perf" and typ == "result":
            if passed: failures.append("multiple_result")
            passed = (a[3] == "PASS" and kv(a[4:]).get("reason") == 0 and int(a[2]) == role)
            if not passed: failures.append("result_fail")
        elif prefix == "perf" and ("FAIL" in a or typ == "acquire_error"):
            failures.append("firmware_fail")
        elif prefix == "will_perf_v1" and typ == "mode":
            d = kv(a[2:]); active = ("candidate" if d["candidate"] else "baseline", d["iteration"])
            if active in legacy: failures.append("duplicate_mode")
            legacy[active] = {}
        elif prefix == "will_flash_v1" and typ in {"baseline","quantum","bounce1024","bounce512","candidate"}:
            d = kv(a[2:]); k = (typ, d["iteration"])
            if k in rows: failures.append("duplicate_flash")
            rows[k] = {}
            metric(rows[k], "flash", FLASH, d)
            if (d.get("program_bytes") != 65536 or
                sum(d.get(x, -65536) for x in ("internal_bytes","external_bytes","unknown_bytes")) != 65536):
                failures.append("invalid_program_count")
        elif prefix == "will_perf_v1" and typ == "loader_window" and active:
            d = kv(a[2:]); metric(legacy[active],"loader",LOADER,d)
        elif prefix == "will_perf_v1" and typ == "preerase_gate" and active:
            metric(legacy[active],"loader",("denied",),kv(a[2:]))
        elif prefix == "will_perf_v1" and typ == "provider_window":
            d=kv(a[2:]);k=("candidate" if d["mode"] else "baseline", d["iteration"])
            if k in provider: failures.append("duplicate_provider_window")
            provider[k]={"provider.valid":d.get("valid",0)}
            metric(provider[k],"provider",PROVIDER,d)
            if d.get("valid") != 1 or d.get("pulls") != 9 or d.get("bytes") != 65536:
                failures.append("invalid_provider_window")
        elif prefix == "will_perf_v1" and typ == "mixed":
            op = next((f[3:] for f in a[2:] if f.startswith("op=")), "")
            d = kv(f for f in a[2:] if not f.startswith("op="))
            ordinal = d["ordinal"]-1
            i = ordinal//2
            mode="candidate" if (i+ordinal%2)&1 else "baseline"
            row=mixed.setdefault((mode,i),{})
            if op not in ("fetch","acquire","return","submit") or "mixed."+op+".status" in row:
                failures.append("invalid_mixed_operation")
            metric(row,"mixed."+op,("status","overlap","us","tx","rx","retries","mac_failed","q0"),d)
            if d.get("status") != 0: failures.append("mixed_operation_failed")
        elif prefix == "will_perf_v1" and typ == "provider_result":
            overflow=kv(a[2:]).get("overflow")
            if overflow: failures.append("provider_overflow")
        elif prefix == "perf" and active and typ in {"code","hot","radio","code_stages","code_net","pipeline"}:
            event = a[2] if typ == "code" else typ
            if event in LEGACY:
                metric(legacy[active],event,LEGACY[event],kv(a[3:] if typ=="code" else a[2:]))
    if role not in (1,2) or not passed: failures.append("missing_pass")
    for k, legacy_row in legacy.items():
        if k not in rows: failures.append("missing_flash_row")
        else: rows[k].update(legacy_row)
        correctness = dict(cold_bytes=legacy_row.get("cold.bytes"),
                           cold_downloads=legacy_row.get("cold.downloads"),
                           reopen_downloads=legacy_row.get("reopen.downloads"),
                           reopen_hits=legacy_row.get("reopen.flash_hits"),
                           reopen_writes=legacy_row.get("reopen.writes"),
                           hot_hits=legacy_row.get("hot.hits"),
                           pulls=legacy_row.get("radio.pulls"),
                           pipeline_pages=legacy_row.get("pipeline.pages"),
                           pipeline_fallbacks=legacy_row.get("pipeline.fallbacks"))
        if correctness != dict(cold_bytes=65536,cold_downloads=1,reopen_downloads=0,
                               reopen_hits=1,reopen_writes=0,hot_hits=1000,pulls=9,
                               pipeline_pages=1,pipeline_fallbacks=0):
            failures.append("invalid_io_correctness_or_fallback")
            if k in rows: rows[k]["valid"]=0
    for k, value in mixed.items():
        group=rows if role==1 else provider
        if k not in group: failures.append("mixed_without_phase")
        else: group[k].update(value)
    for row in rows.values(): row.setdefault("valid",1)
    return role, passed, rows, provider, overflow, failures


def aggregates(group, rows, expected):
    metrics=sorted({m for row in rows for m in row})
    for m in metrics:
        v=sorted(row[m] for row in rows if m in row)
        n=len(v)
        yield (group,m,n,expected,expected-n,round(statistics.mean(v),3),
               statistics.median(v),v[math.ceil(.95*n)-1],v[-1],sum(v))


def compare(rows, modes, repeats):
    all_groups = []
    for mode in modes:
        vals=[row for (m,_),row in rows.items() if m==mode and row.get("valid",1)]
        all_groups.extend(aggregates(mode,vals,repeats))
        if mode == "baseline": continue
        pairs=[]
        for i in range(repeats):
            a,b=rows.get(("baseline",i)),rows.get((mode,i))
            if not a or not b or not a.get("valid",1) or not b.get("valid",1):continue
            pairs.append({k:b[k]-a[k] for k in b.keys() & a.keys() if k!="valid"})
        all_groups.extend(aggregates(mode+"_minus_baseline",pairs,repeats))
    return all_groups


def self_test():
    def f(mode,i):
        return (f"will_flash_v1,{mode},iteration={i},program_bytes=65536,internal_bytes=65536,"
                "external_bytes=0,unknown_bytes=0,program_calls=8,program_us=10")
    r=parse("\n".join(["perf,start,1",*(f(m,i) for m in ("baseline","quantum","bounce1024") for i in range(2)),
                        "perf,result,1,PASS,reason=0"]))
    assert r[0]==1 and r[1] and len(r[2])==6 and not r[-1]
    assert parse("perf,start,2\nperf,result,2,PASS,reason=0")[1]
    assert parse("perf,start,1\nperf,FAIL,test")[-1]
    pairs=compare(r[2],("baseline","quantum","bounce1024"),2)
    assert any(x[:5]==("quantum_minus_baseline","flash.program_us",2,2,0) and x[5]==0 for x in pairs)
    print("PASS synthetic offline modes, paired deltas and missing-pass checks")


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("logs",nargs="*")
    p.add_argument("--kind",choices=("offline","io"),default="offline")
    p.add_argument("--repeats",type=int,default=2)
    p.add_argument("--bounce512",action="store_true")
    p.add_argument("--mixed",action="store_true",help="require one fetch, acquire and return per mode")
    p.add_argument("--self-test",action="store_true")
    a=p.parse_args()
    if a.self_test: self_test();return
    if len(a.logs) not in (1,2) or not 1<=a.repeats<=5:p.error("need one or two logs and 1..5 repetitions")
    logs=[parse(Path(p).read_text(encoding="utf-8",errors="replace")) for p in a.logs]
    by_role={r[0]:r for r in logs}
    if 1 not in by_role or (a.kind=="io" and set(by_role)!={1,2}):
        p.error("cannot identify required roles")
    consumer=by_role[1]
    modes=("baseline","candidate") if a.kind=="io" else ("baseline","quantum","bounce1024") + (("bounce512",) if a.bounce512 else ())
    expected={(m,i) for m in modes for i in range(a.repeats)}
    issues=[x for r in logs for x in r[-1]]
    if set(consumer[2])!=expected: issues.append("missing_or_extra_loader_samples")
    if a.kind=="io" and set(by_role[2][3])!=expected:issues.append("missing_or_extra_provider_windows")
    if a.kind=="io" and by_role[2][4] is None:issues.append("missing_provider_result")
    if a.mixed:
        for k in expected:
            local=consumer[2].get(k,{})
            remote=by_role[2][3].get(k,{}) if 2 in by_role else {}
            for op,d in (("fetch",local),("acquire",local),("return",remote)):
                if d.get("mixed."+op+".status") != 0: issues.append("missing_or_failed_mixed_"+op)
    w=csv.writer(__import__("sys").stdout,lineterminator="\n")
    w.writerow(("group","metric","n","expected","missing","mean","median","p95","max","sum"))
    w.writerows(compare(consumer[2],modes,a.repeats))
    if a.kind=="io":
        w.writerows(compare(by_role[2][3],modes,a.repeats))
    for issue in sorted(set(issues)):
        w.writerow(("validation",issue,issues.count(issue),"","","","","","",""))
    w.writerow(("validation","pass",int(not issues),1,int(bool(issues)),"","","","",""))
    if issues:raise SystemExit(1)


if __name__=="__main__": main()
