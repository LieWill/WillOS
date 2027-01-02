#!/usr/bin/env python3
"""Offline single-page WCP trace decomposition. No serial/credentials.
Usage: python analyze_single_trace.py DIRECTORY_OR_SUMMARY [--csv OUTPUT]
Only local modulo-2^32 microseconds are differenced. JSON stdout; optional
CSV flattened metrics. Accepts embedded valid R/F records or older COM logs
with exact ST END counts. Ambiguous/missing events are null, never guessed."""
import argparse, collections, csv, json, re, statistics
from pathlib import Path

MASK=0xffffffff; HALF=1<<31
ACQ,DATA,TAKEN,ACK=45,46,47,5
MSG={45:"ACQUIRE",46:"TRANSFER",47:"TAKEN",54:"TAKEN_QUERY",5:"ACK",7:"WINDOW",55:"SYNC_OP",56:"SYNC_RESULT"}
APP,Q,SUBMIT,TXCB,RX,DISP,H_TX,H_RX,RETRY,OWNER,FINISH=1,2,3,4,5,6,9,10,12,14,15
F_Q,F_SUB,F_REJECT,F_CB,F_RX,F_DISP,F_ACK,F_RETRY,F_REQ,F_PUB,F_AUTH=7,8,9,10,11,12,13,14,15,16,25

def off(t,anchor):
    n=(int(t)-int(anchor))&MASK
    return n-HALF*2 if n>=HALF else n
def interval(a,b):
    if a is None or b is None:return None
    d=(int(b)-int(a))&MASK
    return d if d<HALF else None
def first(rows):return rows[0][0] if rows else None
def last(rows):return rows[-1][0] if rows else None
def sort_at(rows,anchor):return sorted(rows,key=lambda r:off(r[0],anchor))
def msgname(n):return MSG.get(n,str(n))
def node_from_line(line):
    if not line.startswith(("ST SESSION ","ST STATP ","ST BOUND ","ST BATCH ","ST OWNERS ")):return None
    m=re.search(r'\bnode=(\d+)\b',line)
    return int(m.group(1))-1 if m else None
def load_legacy_logs(directory):
    boards={}
    for path in sorted(directory.glob("COM*.log")):
        blocks=[];r=[];f=[];node=None;fend=None;bad=False
        with path.open(encoding="utf-8",errors="replace") as stream:
            for line in stream:
                line=line.strip();n=node_from_line(line)
                if n is not None:
                    if node is not None and n!=node:raise ValueError(f"{path.name}: conflicting logical node")
                    node=n
                if line.startswith("ST ARMED"):
                    if r or f:bad=True
                    r=[];f=[];fend=None;bad=False
                elif line.startswith(("R ","F ")):
                    try:
                        vals=list(map(int,line.split()[1:]));assert len(vals)==(5 if line[0]=="R" else 8)
                        assert all(0<=n<=MASK for n in vals)
                        (r if line[0]=="R" else f).append(vals)
                    except (ValueError,AssertionError):bad=True
                elif line.startswith("ST FLOW_END "):
                    m=re.fullmatch(r"ST FLOW_END events=(\d+) overflow=(\d+)",line)
                    if m is None:bad=True
                    elif fend is not None:bad=True
                    else:fend=tuple(map(int,m.groups()))
                elif line.startswith("ST END "):
                    m=re.fullmatch(r"ST END events=(\d+) overflow=(\d+)",line)
                    ok=bool(m and int(m.group(1))==len(r) and int(m.group(2))==0 and not bad)
                    if f or fend:ok=ok and fend==(len(f),0)
                    blocks.append(dict(valid=bool(ok),short=r,flow=f,evidence="log",end=line))
                    r=[];f=[];fend=None;bad=False
        if node is not None and blocks:
            if node in boards:raise ValueError(f"duplicate logical node {node+1}")
            boards[node]=blocks
    return boards
def rsel(rows,event,typ,txn,anchor,seq=None):
    return sort_at([r for r in rows if r[1]==event and r[2]==typ and r[3]==txn and (seq is None or r[4]==seq)],anchor)
def fsel(rows,event,typ,txn,peer,anchor):
    return sort_at([f for f in rows if f[1]==event and f[2]==typ and f[5]==txn and f[3]==peer],anchor)
def mark(rows,event,tag,page,anchor):
    return sort_at([r for r in rows if r[1]==event and r[3]==tag and r[4]==page],anchor)
def stats(values):
    if not values:return dict(n=0,mean=None,p50=None,p95=None,max=None)
    s=sorted(values);return dict(n=len(s),mean=statistics.mean(s),p50=statistics.median(s),p95=s[(95*len(s)+99)//100-1],max=s[-1])
def txrx_local(rows,flow,txn,peer,typ,event,anchor):
    """When F exists, require corroborating peer+seq for wire R events.
    F and R timestamp pairs need not be identical for TX_SUBMIT; use F
    because its submission stamps are actual same-node timestamps.
    HMAC R has only txn/type; caller qualifies unique peer before use."""
    evmap={Q:F_Q,SUBMIT:F_SUB,RX:F_RX,DISP:F_DISP}
    # Fixture can intentionally compile F only for WDSM request/publish
    # markers. Absence of any matching wire event kind is not a missing
    # WST event: fallback to unique txn/type R records in the single probe.
    # If F records of that kind exist for another peer, do not fallback.
    if flow and event in evmap and any(x[1]==evmap[event] and x[2]==typ and x[5]==txn for x in flow):
        matches=fsel(flow,evmap[event],typ,txn,peer,anchor)
        if event==SUBMIT:
            rejected=fsel(flow,F_REJECT,typ,txn,peer,anchor)
            matches=accepted_attempts(matches,rejected,anchor,lambda x:(x[4],x[6]))
        return matches  # missing evidence stays missing
    matches=rsel(rows,event,typ,txn,anchor)
    if event==SUBMIT:
        matches=accepted_attempts(matches,rsel(rows,16,typ,txn,anchor),anchor,lambda x:x[4])
    return matches

def accepted_attempts(submits,rejects,anchor,key):
    # WST/WFT submit is recorded immediately before SDK call. An explicit
    # reject follows its own attempt synchronously; do not count it as a
    # submitted packet. No inference about over-the-air delivery.
    pending={}
    failed=set()
    events=sorted([(off(x[0],anchor),0,i,x) for i,x in enumerate(submits)]+
                  [(off(x[0],anchor),1,i,x) for i,x in enumerate(rejects)])
    for _,kind,i,x in events:
        if kind==0:pending[key(x)]=i
        elif key(x) in pending:failed.add(pending.pop(key(x)))
    return [x for i,x in enumerate(submits) if i not in failed]
def counts(rows,flow):
    c=collections.Counter(msgname(r[2]) for r in rows if r[1]==RETRY)
    txcb=[r for r in rows if r[1]==TXCB]
    return dict(rto_by_type=dict(c),timer_retries_by_type=dict(collections.Counter(msgname(r[2]) for r in rows if r[1]==RETRY and r[4]==0)),
                fast_retries_by_type=dict(collections.Counter(msgname(r[2]) for r in rows if r[1]==RETRY and r[4]==1)),
                sdk_callbacks=len(txcb),sdk_failed=sum(r[4]!=0 for r in txcb),sdk_pending_max=max([r[3] for r in txcb],default=0))
def peer_unique(flow,typ,txn,expected):
    return not flow or all(f[3]==expected for f in flow if f[1] in (F_Q,F_SUB,F_RX,F_DISP,F_AUTH) and f[2]==typ and f[5]==txn)

def analyze(case,index,traces):
    row=case.get("row",{});flows=row.get("flows",[])
    out={"probe":index,"name":case.get("name",row.get("workload")),"mode":case.get("mode",row.get("mode")),"valid":False,"notes":[]}
    if len(flows)!=1 or len(flows[0].get("pages",[]))!=1:
        out["notes"].append("not a single-flow single-page probe; no per-transaction attribution")
        return out
    f=flows[0];batch=f["batch"];page=f["pages"][0];req=int(f["node"]);sources=f.get("sources",[])
    if len(sources)!=1 or batch.get("errors") or page.get("rc",0)!=0:
        out["notes"].append("unknown source or unsuccessful page");return out
    source=int(sources[0]);tag=f["tag"];pg=page["page"];anchor=batch["begin_us"]&MASK
    out.update(requester_node=req+1,planned_source_node=source+1,page=pg,tag=tag,batch_us=batch["acquired_us"],page_us=page.get("elapsed_us"))
    if req>=len(traces) or not traces[req] or not traces[req].get("valid"):
        out["notes"].append("missing or invalid requester trace");return out
    r0=traces[req]["short"];f0=traces[req].get("flow",[])
    bound=int(batch["acquired_us"])+1000
    rr=sort_at([r for r in r0 if -1000<=off(r[0],anchor)<=bound],anchor)
    fr=sort_at([r for r in f0 if -1000<=off(r[0],anchor)<=bound],anchor)
    pubs=[x for x in fr if x[1]==F_PUB and x[6]==pg and x[2]==DATA]
    reqs=[x for x in fr if x[1]==F_REQ and x[6]==pg and x[2]==ACQ]
    if f0:
        if len(pubs)!=1 or not any(q[5]==pubs[0][5] and q[7]==pubs[0][7] for q in reqs):
            out["notes"].append("missing/ambiguous F publication or matching request");return out
        pub=pubs[0];txn=pub[5];src=pub[3]-1;pubtime=pub[0]
        out.update(generation=pub[7],actual_source_node=src+1,match="F page+generation+txn+peer")
        if src!=source:out["notes"].append("actual provider differs from planned source")
    else:
        candidates={r[3] for r in rr if r[1]==Q and r[2]==ACQ}
        candidates &= {r[3] for r in rr if r[1]==RX and r[2]==DATA}
        if len(candidates)!=1:
            out["notes"].append("legacy R-only transaction ambiguous/missing");return out
        txn=candidates.pop();src=source;pubtime=None
        out["match"]="legacy R-only unique txn; peer from runner, unverified wire peer"
    out["txn"]=txn; out["valid"]=True
    out["wire_trace_evidence"]="F with peer" if any(x[1] in (F_Q,F_SUB,F_RX,F_DISP) and x[5]==txn for x in fr) else "R-only wire events in single transaction; F binds page/peer when available"
    if src<0 or src>=len(traces) or src==req:out["notes"].append("source trace not available")
    if not peer_unique(fr,ACQ,txn,src+1) or not peer_unique(fr,DATA,txn,src+1):
        out["notes"].append("request attempted multiple peers; single-source attribution omitted")
        return out
    ow=[r for r in rr if r[1]==OWNER and r[3]==tag and r[4]==1]
    app=mark(rr,APP,tag,pg,anchor);done=mark(rr,FINISH,tag,pg,anchor)
    # If marker absent use actual runner page callback timestamp, clearly label.
    callback=last(done)
    if callback is None and page.get("end_us") is not None:callback=(anchor+page["end_us"])&MASK
    appstamp=first(app)
    if appstamp is None and page.get("start_us") is not None:appstamp=(anchor+page["start_us"])&MASK
    owner=first(ow) if len(ow)==1 else anchor
    q=txrx_local(rr,fr,txn,src+1,ACQ,Q,anchor);sub=txrx_local(rr,fr,txn,src+1,ACQ,SUBMIT,anchor)
    rx=txrx_local(rr,fr,txn,src+1,DATA,RX,anchor);dispatch=txrx_local(rr,fr,txn,src+1,DATA,DISP,anchor)
    # Exclude retransmissions received after publication/callback.
    end=pubtime if pubtime is not None else callback
    if end is not None:
        rx=[x for x in rx if interval(x[0],end) is not None]
        dispatch=[x for x in dispatch if interval(x[0],end) is not None]
    m=dict(owner_to_app_us=interval(owner,appstamp),owner_to_acquire_enqueue_us=interval(owner,first(q)),
           app_to_acquire_enqueue_us=interval(appstamp,first(q)),acquire_enqueue_to_first_submit_us=interval(first(q),first(sub)),
           acquire_submit_to_first_data_rx_us=interval(first(sub),first(rx)),
           acquire_submit_to_last_data_rx_us=interval(first(sub),last(rx)),
           acquire_submit_to_first_data_dispatch_us=interval(first(sub),first(dispatch)),
           acquire_submit_to_last_data_dispatch_us=interval(first(sub),last(dispatch)),
           data_rx_span_us=interval(first(rx),last(rx)),data_dispatch_span_us=interval(first(dispatch),last(dispatch)),
           first_data_rx_to_first_dispatch_us=interval(first(rx),first(dispatch)),
           last_data_dispatch_to_publication_us=interval(last(dispatch),pubtime),
           publication_to_callback_us=interval(pubtime,callback),
           last_data_dispatch_to_callback_us=interval(last(dispatch),callback),
           owner_to_callback_us=interval(owner,callback))
    h=lambda event,typ:[r[4] for r in rr if r[1]==event and r[2]==typ and r[3]==txn]
    out["requester"]={"metrics_us":m,"markers":dict(owner="WST_OWNER" if ow else "BATCH",app="WST_APP" if app else "PAGE",callback="WST_FINISH" if done else "PAGE",publication="WFT_PAGE_PUBLISH" if pubtime is not None else None),
       "acquire_submit_count":len(sub),"data_rx_count":len(rx),"data_dispatch_count":len(dispatch),
       "hmac_tx_acquire_us":h(H_TX,ACQ),"hmac_rx_transfer_us":h(H_RX,DATA),"hmac_tx_taken_us":h(H_TX,TAKEN),
       "transaction_retry_by_type":dict(collections.Counter(msgname(r[2]) for r in rr if r[1]==RETRY and r[3]==txn)),
       "local_probe_counters":counts(rr,fr)}
    # Known source: derive its own anchor from its first recorded timestamp.
    if src<0 or src>=len(traces) or not traces[src] or not traces[src].get("valid"):
        out["notes"].append("missing/invalid source trace");return out
    sr=traces[src]["short"];sf=traces[src].get("flow",[])
    if not sr:out["notes"].append("empty source trace");return out
    sa=sr[0][0]
    if not all(peer_unique(sf,t,txn,req+1) for t in (ACQ,DATA,TAKEN)):
        out["notes"].append("source trace has same txn with different peer; omit ambiguous source stages");return out
    sd=txrx_local(sr,sf,txn,req+1,ACQ,DISP,sa);sq=txrx_local(sr,sf,txn,req+1,DATA,Q,sa)
    ss=txrx_local(sr,sf,txn,req+1,DATA,SUBMIT,sa);st=txrx_local(sr,sf,txn,req+1,TAKEN,DISP,sa)
    if len(sq)!=1:
        out["notes"].append("source transfer enqueue missing/ambiguous; no source timing joins");return out
    # Source submit may include retries. F flags identify fragment; take first
    # occurrence per fragment, then compare first/last original submissions.
    source_wire=any(x[1]==F_SUB and x[2]==DATA and x[5]==txn and x[3]==req+1 for x in sf)
    if source_wire:
        frag={}
        for t in ss:frag.setdefault(t[4]&63,t)
        initial=sort_at(list(frag.values()),sa)
        initial=initial if set(frag)=={0,1,2} else []
    else:
        initial=ss[:3] if len(ss)>=3 and len({x[4] for x in ss[:3]})==1 else []
    # ACK to actual TAKEN is feedback whose transaction equals TAKEN sequence.
    # Broadcast TAKEN can have no reliable ACK; do not infer one.
    taken=next((x for x in st if last(initial) is not None and interval(last(initial),x[0]) is not None),None)
    ack=[]
    if taken:
        seq=taken[6] if len(taken)==8 else taken[4]
        # A broadcast inspection can carry a different sequence namespace;
        # only F-authenticated unicast receipt is eligible for exact ACK join.
        authenticated_unicast=(len(taken)==5 or any(x[6]==seq for x in fsel(sf,F_AUTH,TAKEN,txn,req+1,sa)))
        if authenticated_unicast:
            ack=txrx_local(sr,sf,seq,req+1,ACK,SUBMIT,sa)
            ack=[x for x in ack if interval(taken[0],x[0]) is not None]
    # Restrict source HMAC/RTO counters to known txn when possible; SDK callback
    # count is whole local trace (aggregate, no reliable frame ID).
    sh=lambda event,typ:[r[4] for r in sr if r[1]==event and r[2]==typ and r[3]==txn]
    sm=dict(acquire_dispatch_to_transfer_enqueue_us=interval(first(sd),first(sq)),
            transfer_enqueue_to_first_submit_us=interval(first(sq),first(ss)),
            transfer_first_to_last_original_submit_us=interval(first(initial),last(initial)),
            transfer_last_original_submit_to_taken_dispatch_us=interval(last(initial),taken[0] if taken else None),
            taken_dispatch_to_ack_submit_us=interval(taken[0] if taken else None,first(ack)))
    out["source"]={"metrics_us":sm,"acquire_dispatch_count":len(sd),"data_submit_count":len(ss),"original_fragment_count":len(initial),"taken_dispatch_count":len(st),
      "original_fragment_evidence":"F fragment IDs" if source_wire else "R first three same-sequence submits (fragment IDs absent, not proof of distinct fragments)",
      "taken_ack_evidence":"authenticated unicast peer+seq" if taken and len(taken)==8 and ack else "R sequence-only candidate; peer/reliable bit unverified" if ack else None,
      "hmac_rx_acquire_us":sh(H_RX,ACQ),"hmac_tx_transfer_us":sh(H_TX,DATA),"hmac_rx_taken_us":sh(H_RX,TAKEN),
      "transaction_retry_by_type":dict(collections.Counter(msgname(r[2]) for r in sr if r[1]==RETRY and r[3]==txn)),
      "local_probe_counters":counts(sr,sf)}
    return out

def run(path):
    path=Path(path);directory=path if path.is_dir() else path.parent
    doc=json.loads((directory/"summary.json" if path.is_dir() else path).read_text(encoding="utf-8-sig"))
    cases=doc.get("trace_cases",[]);legacy=None;out=[]
    for i,c in enumerate(cases):
        traces=c.get("traces")
        if traces is None:
            if legacy is None:legacy=load_legacy_logs(directory)
            traces=[legacy.get(n,[])[i] if i<len(legacy.get(n,[])) else None for n in range(max(legacy,default=-1)+1)]
            # Verify ordinal mapping to summary end records where supplied.
            ends=c.get("dumps",c.get("ends",[]))
            if ends:
                for j,t in enumerate(traces):
                    if t and j<len(ends) and t["end"]!=ends[j]:t={**t,"valid":False};traces[j]=t
            if any(len(v)!=len(cases) for v in legacy.values()):
                traces=[None]*len(traces)
        out.append(analyze(c,i,traces))
    groups={}
    for mode in sorted({str(x.get("mode")) for x in out}):
        selected=[x for x in out if str(x.get("mode"))==mode and x.get("valid")]
        metrics=collections.defaultdict(list)
        for row in selected:
            for who in ("requester","source"):
                for k,v in row.get(who,{}).get("metrics_us",{}).items():
                    if v is not None:metrics[f"{who}.{k}"].append(v)
        groups[mode]={"probes":len(selected),"metrics_us":{k:stats(v) for k,v in metrics.items()}}
    return {"probe_count":len(cases),"valid_single_probe_count":sum(bool(x["valid"]) for x in out),"clock_rule":"all durations local monotonic MCU microseconds; never cross-clock subtraction; submit excludes explicit SDK rejection but is not RF delivery; SDK callbacks aggregate only","probes":out,"by_mode":groups}

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("path",type=Path);p.add_argument("--csv",type=Path);a=p.parse_args()
    result=run(a.path)
    if a.csv:
        rows=[]
        for item in result["probes"]:
            row={k:v for k,v in item.items() if not isinstance(v,(list,dict))}
            row["notes"]="; ".join(item["notes"])
            for role in ("requester","source"):
                for k,v in item.get(role,{}).get("metrics_us",{}).items():row[f"{role}.{k}"]=v
            rows.append(row)
        fields=list(dict.fromkeys(k for row in rows for k in row))
        with a.csv.open("w",newline="",encoding="utf-8") as f:
            w=csv.DictWriter(f,fieldnames=fields);w.writeheader();w.writerows(rows)
    print(json.dumps(result,indent=2,ensure_ascii=False))
if __name__=="__main__":main()
