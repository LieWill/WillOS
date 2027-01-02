"""Manual, RAM-only dual-C61 multifault validation; never writes Flash.
Requires independently identified and backed-up experimental boards, each
running the matching App. Without --run only READY/geometry are verified.
Only known serial commands are issued once. No retry of an ambiguous CASE.
"""
if not __debug__:
    raise SystemExit("Assertions required; do not use -O/PYTHONOPTIMIZE")
import argparse
import importlib.util
import json
import math
import re
from pathlib import Path
import secrets
import statistics
import time
from concurrent.futures import ThreadPoolExecutor
from safe_exchange import Exchange, last_observed

# Share the existing role-checking serial transport and secret-redacted log
# implementation. All state-changing commands remain single-shot.
spec = importlib.util.spec_from_file_location(
    "serial_helper", Path(__file__).parent.parent / "transparent_full/run_full.py"
)
serial_helper = importlib.util.module_from_spec(spec)
spec.loader.exec_module(serial_helper)
Link = serial_helper.Link
def metrics(line):
    return {k:int(v,16 if k in ("pc","expected_pc","va","pa","last_pc") else 10)
            for k,v in re.findall(r"([a-z_0-9]+)=(-?[0-9a-f]+)(?=\s|$)",line)}

def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port-a", required=True)
    p.add_argument("--port-b", required=True)
    p.add_argument("--mac-a", required=True, type=serial_helper.mac_value)
    p.add_argument("--mac-b", required=True, type=serial_helper.mac_value)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--run", action="store_true")
    p.add_argument("--repeats", type=int, default=6, help="ABBA pairs per cohort; 6 means 24 cases")
    p.add_argument("--serial-only", action="store_true", help="only sequential baseline (also valid on old one-slot build)")
    args = p.parse_args()
    assert args.port_a != args.port_b and args.mac_a != args.mac_b
    assert 1 <= args.repeats <= 20
    return args

def wait_matching(l, marker, after, timeout=30):
    return l.wait(marker, after=after, timeout=timeout).group(0)

def result(l, command, marker, timeout=45):
    x = Exchange(l, command, timeout=timeout)
    row = metrics(x.wait(marker))
    # Only an already-issued STAT may be consumed here. A STAT flush never
    # substitutes for a business result. For a STAT command itself use the
    # later explicit snapshot if both valid rows were received.
    flushed = x.finish()
    return metrics(flushed) if command == "STAT" and flushed is not None else row

def pair_stat(a, b):
    return [result(l, "STAT", r"FULL NET .*") for l in (a, b)]

def delta(before, after, key):
    return [x[key]-y[key] for x,y in zip(after,before)]

def report_rows(values):
    def q(p):
        return sorted(values)[max(0,math.ceil(len(values)*p)-1)]
    return dict(n=len(values),mean_us=statistics.mean(values),
                p50_us=statistics.median(values),p95_us=q(.95),
                minimum_us=min(values),maximum_us=max(values))

def run(args):
    serial_helper.out = args.out
    args.out.mkdir(parents=True, exist_ok=False)
    a,b = Link(args.port_a,"A",args.mac_a),Link(args.port_b,"B",args.mac_b)
    summary=dict(result="NOT_RUN",entries=[],guards=[],measurements=[])
    try:
        with ThreadPoolExecutor(2) as ex:
            list(ex.map(lambda l:l.boot(), (a,b)))
        ready=[metrics(l.wait(r"FULL MFREADY .*", timeout=60).group(0)) for l in (a,b)]
        caps=[metrics(l.wait(r"PAIR CAP va=.*",timeout=30).group(0)) for l in (a,b)]
        assert ready[0]["va"]==ready[1]["va"] and ready[0]["va"]%1048576==0
        assert ready[0]["multi"]==ready[1]["multi"]
        if not args.serial_only:
            assert ready[0]["multi"]==1
        for r,c in zip(ready,caps):
            assert (r["config"],r["hardware"],r["manual"])==(16384,16384,1),r
            assert (c["bytes"],c["mmu"],c["pages"],c["contiguous"])==(1048576,16384,64,1),c
        summary.update(ready=ready,caps=caps,result="MANUAL_IDLE")
        if not args.run:return
        pmk,lmk=secrets.token_hex(16),secrets.token_hex(16)
        epoch=int(time.time()*1000000)
        a.hide=b.hide=[pmk,lmk,a.mac,b.mac]
        a.send(f"RUN 1 {b.mac} {pmk} {lmk} {epoch}")
        b.send(f"RUN 2 {a.mac} {pmk} {lmk} {epoch+1}")
        a.wait(r"FULL ONLINE node=1",timeout=45)
        b.wait(r"FULL ONLINE node=2",timeout=45)
        exchange=Exchange(a,"ALLOC",timeout=40)
        exchange.wait(r"^FULL MFALLOC_DONE n=4$")
        alloc={}
        for row in a.data[exchange.after:exchange.last_index+1]:
            if row.startswith("FULL MFALLOC "):
                m=metrics(row);assert m["page"] not in alloc and m["gen"]>0
                alloc[m["page"]]=m["gen"]
        assert len(alloc)==4,alloc
        exchange.finish()
        pages=sorted(alloc)
        # Separate fixture-specific negative tests from timing.
        stale=result(b,f"STALE {pages[0]}:{alloc[pages[0]]}",r"^FULL MFSTALE .*")
        assert stale["rc"]!=0 and stale["entered"]==stale["restores"]==0 and stale["deny"]==1,stale
        summary["stale"]=stale
        seq=0;version=10
        def nxt(mode):
            nonlocal seq,version
            seq+=1;version+=1
            pg=(pages[0],pages[1]) if mode!=3 else (pages[2],pages[2])
            # Source must own both pages immediately before each measured case.
            init=(pages[0],pages[1]) if mode!=3 else (pages[2],pages[3])
            x=result(a,f"SET {version} {init[0]}:{alloc[init[0]]} {init[1]}:{alloc[init[1]]}",rf"^FULL MFSET node=1 status=-?\d+ ver={version} .*")
            assert x["ver"]==version and x["node"]==1 and x["status"]==x["errors"]==0 and x["words"]==2048,x
            # SET returning proves application scopes are closed and custody used;
            # additional read-only snapshots wait until frozen predecessors settle.
            before=pair_stat(a,b)
            exchange=Exchange(b,f"CASE {seq} {mode} {version} {pg[0]}:{alloc[pg[0]]} {pg[1]}:{alloc[pg[1]]}",timeout=45)
            case=metrics(exchange.wait(rf"^FULL MFCASE seq={seq} mode={mode} .*"))
            work=[metrics(exchange.wait(rf"^FULL MFWORK seq={seq} worker={i} .*")) for i in range(2)]
            assert case["seq"]==seq and case["mode"]==mode,case
            assert all(w["seq"]==seq and w["worker"]==i and w["page"]==pg[i] for i,w in enumerate(work)),work
            for i,w in enumerate(work):
                denied=(mode==4 and i==0)
                assert w["errors"]==w["escaped"]==0 and w["words"]==1024 and w["after"]==(0 if denied else 1024) and w["checks"]==w["grant_ok"],(case,w)
                assert (w["status"]!=0 if denied else w["status"]==0),(mode,w)
            assert (case["loads"],case["stores"],case["restores"],case["idle_deny"],case["parked_deny"])==(3 if mode==4 else 2,0,2,1,1),case
            assert case["pc"]==case["expected_pc"]!=0,case
            multi=None
            if ready[0]["multi"]:
                multi=metrics(exchange.wait(rf"^FULL MFMULTI seq={seq} .*"))
                assert multi["seq"]==seq,multi
                assert (multi["faults"],multi["restores"],multi["denied"])==(3 if mode==4 else 2,2,1 if mode==4 else 0),multi
                if mode!=0:assert multi["contexts_peak"]>=2,multi
                if mode==3:assert multi["coalesced"]>=1,multi
            exchange.finish()
            after=pair_stat(a,b)
            publications=delta(before,after,"published")
            assert publications==[0,1 if mode==3 else 2],(mode,publications,before,after)
            assert delta(before,after,"auth_fail")==[0,0],(before,after)
            row=dict(seq=seq,mode=mode,versions=version,case=case,worker=work,multi=multi,
                     before=before,after=after,publications=publications,frames=sum(delta(before,after,"tx")),retries=sum(delta(before,after,"retries")))
            summary["entries"].append(row)
            print(f"MF validated: seq {seq}, mode {mode}, actual fault restores 2, publications {publications[1]}",flush=True)
            return row
        if not args.serial_only:
            # Dedicated Park checks actual hardware state in three scheduled
            # contexts (A/B application worker and ordinary main task).
            summary["guards"].append(nxt(2))
            summary["guards"].append(nxt(3))
            summary["guards"].append(nxt(4))
        modes=(0,0,0,0) if args.serial_only else (0,1,1,0)
        for _ in range(args.repeats):
            for mode in modes:summary["measurements"].append(nxt(mode))
        aggregates={}
        for mode in sorted(set(x["mode"] for x in summary["measurements"])):
            rows=[x for x in summary["measurements"] if x["mode"]==mode]
            total=[r["case"]["us"] for r in rows]
            aggregates[str(mode)]=dict(scope=report_rows(total),
              first_tail=report_rows([r["case"]["first_tail_us"] for r in rows]),
              first_fault=report_rows([w["first_us"] for r in rows for w in r["worker"]]),
              pages_per_s=2*len(rows)*1e6/sum(total),
              frames=sum(r["frames"] for r in rows),
              retries=sum(r["retries"] for r in rows),samples=len(rows))
        summary["aggregates"]=aggregates
        summary["result"]="PASS"
    except Exception as e:
        summary["result"]="FAIL";summary["error_type"]=type(e).__name__
        summary["error"]=str(e)
        # No new I/O after the exchange budget fails: preserve both sides'
        # already-observed last snapshots and redacted tail evidence.
        summary["last_observed"]={"A":last_observed(a),"B":last_observed(b)}
        raise
    finally:
        a.close();b.close()
        (args.out/"summary.json").write_text(json.dumps(summary,indent=2)+"\n",encoding="utf-8")

if __name__=="__main__":
    run(parse_args())
