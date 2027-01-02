"""RAM-only three-C61 explicit page migration benchmark. No Flash operations.
The host verifies source/target and page content versions before each case;
all device durations remain in their own MCU clock domain.
"""
import argparse, concurrent.futures as cf, hashlib, importlib.util, json, math
from pathlib import Path
import re, secrets, statistics, time, sys, threading
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"multifault"))
from run_joint import abba_batches
if not __debug__:raise RuntimeError("assertions required")

N=3
GAUGES=set("node mode online peers caps q0 q1 q2 reassembly rpeak peerpeak imfree immin imlarge psfree psmin pslarge frozen waiting tx_free large_free rx_free control_queued receipt_occupied receipt_staged host_stat_nudged cpu_valid cpu_total cpu_idle cpu_other cpu_owner cpu_wifi".split())
WORKLOADS=("single","idle","fanin","fanout","triangle1","triangle","mixed","fixed","fixed2","fixed_mixed","bidi","bidi_mixed")
TWO_NODE={"fixed","fixed2","fixed_mixed","bidi","bidi_mixed"}
# (destination, contiguous index offset, width, sources, mix, synchronization peer)
def plan(name,role):
    a,b,c=(role,(role+1)%3,(role+2)%3)
    if name=="single":return [(b,0,1,[a],0,c)]
    if name=="triangle1":return [(b,0,1,[a],0,c),(c,1,1,[b],0,a),(a,2,1,[c],0,b)]
    if name=="idle":return [(b,0,2,[a,a],0,c)]
    if name=="fanout":return [(b,0,2,[a,a],0,c),(c,2,2,[a,a],0,b)]
    if name=="fanin":return [(a,0,2,[b,c],0,b)]
    if name in ("triangle","mixed"):
        m=2 if name=="mixed" else 0
        return [(b,0,2,[a,a],m,c),(c,2,2,[b,b],m,a),(a,4,2,[c,c],m,b)]
    raise ValueError(name)
def plan_for(name,role,n):
    assert n in (2,3)
    if name in TWO_NODE:
        a,b=0,1
        if role%2:a,b=b,a
        width=1 if name=="fixed" else 2
        mixed=2 if name in ("fixed_mixed","bidi_mixed") else 0
        if name in ("bidi","bidi_mixed"):return [(b,0,2,[a,a],mixed,a),(a,2,2,[b,b],mixed,b)]
        return [(b,0,width,[a]*width,mixed,a)]
    assert n==3
    return plan(name,role)

def strict_fields(line,prefix,required):
    assert line.startswith(prefix+" "),line
    d={}
    for x in line[len(prefix)+1:].split():
        k,sep,v=x.partition("=")
        assert sep and re.fullmatch(r"-?\d+",v) and k not in d,line
        d[k]=int(v)
    assert required<=d.keys(),line
    return d
PAGE=set("idx page rc attempts busy start_us end_us elapsed_us".split())
BATCH=set("node width ver acquired_us verify_us signal_us lock_us unlock_us offset errors".split())

def collect_case(b,tag,width,offset,ver,node,expected_pages,timeout=1.0):
    def rows(read,framed):
        pages={};batch=None
        remaining=width+1
        while remaining:
            line=read()
            if line.startswith(f"ST PAGE {tag} "):
                p=strict_fields(line,f"ST PAGE {tag}",PAGE)
                assert p["idx"] not in pages and 0<=p["idx"]<width,p
                pages[p["idx"]]=p;remaining-=1
            elif line.startswith(f"ST BATCH {tag} "):
                assert batch is None
                batch=strict_fields(line,f"ST BATCH {tag}",BATCH);remaining-=1
            elif framed:raise ValueError("unexpected replay row")
        assert batch is not None and sorted(pages)==list(range(width))
        return batch,[pages[i] for i in range(width)]
    def reader(t):
        deadline=time.monotonic()+t
        def read():return b.until(b"ST ",max(.001,deadline-time.monotonic()))
        return read
    replay=False
    try:batch,pages=rows(reader(timeout),False)
    except (TimeoutError,AssertionError):
        replay=True;b.send(f"LAST {tag}")
        begin=b.until(f"ST LAST_BEGIN {tag} ".encode(),30)
        assert begin==f"ST LAST_BEGIN {tag} count={width+1}" or begin==f"ST LAST_BEGIN {tag} {width+1}",begin
        batch,pages=rows(reader(20),True)
        end=b.until(f"ST LAST_END {tag} ".encode(),20)
        assert end==f"ST LAST_END {tag} count={width+1}" or end==f"ST LAST_END {tag} {width+1}",end
    assert (batch["node"],batch["width"],batch["ver"],batch["offset"],batch["errors"])==(node+1,width,ver,offset,0),batch
    for i,p in enumerate(pages):
        assert p["rc"]==0 and p["page"]==expected_pages[i] and p["elapsed_us"]==p["end_us"]-p["start_us"]>=0,p
    return dict(tag=tag,node=node,batch=batch,pages=pages,replayed=replay)

STAT_PARTS=tuple(set(x.split()) for x in (
    "node mode tx rx txbytes rxbytes retries rto1 rtobulk fast",
    "acks windows auth drop macfail busy sdkbusy online q0 q1 q2 reassembly peers caps tx_free large_free rx_free control_queued",
    "acquired data_tx published taken frozen_retries frozen waiting queries migration_bytes redirects hints_learned hint_exchanges",
    "acquire_sup acquire_conf taken_sup taken_conf fragt rpeak p2p_acq_tx p2p_acq_rx p2p_data_tx p2p_data_rx p2p_taken_tx p2p_taken_rx p2p_locate_tx p2p_locate_rx p2p_location_tx p2p_location_rx",
    "imfree immin imlarge psfree psmin pslarge",
    "switches peerpeak muxctl muxtail muxrx muxitx muxirx",
    "bundle bundletail bundlerx bundleitx bundleirx receipt_waits receipt_wakes receipt_occupied receipt_staged receipt_reacquire_proofs",
    "headroom_enter headroom_leave headroom_refused headroom_credit_released headroom_active_us qos_short_boosts qos_peer_switches qos_fresh_deferred receipt_drains receipt_drain_hits",
    "cpu_valid cpu_total cpu_idle cpu_other cpu_owner cpu_wifi action_runs action_pressure_yields self_wakes_elided"))
def stat_parts(b,tag,timeout):
    deadline=time.monotonic()+timeout; parts={}; identity=None;total=None
    nudged=False
    while total is None or len(parts)<total:
        try:
            remaining=deadline-time.monotonic()
            if remaining<=0:raise TimeoutError("STATP part deadline")
            line=b.until(f"ST STATP {tag} ".encode(),remaining)
        except TimeoutError:
            if nudged:raise
            # The USB CDC final packet may be held until another command.
            # SESSION is read-only and cannot overwrite the original STATP
            # snapshot. Keep only matching tag AND sample rows, and never
            # resend a business command or use a different snapshot's rows.
            nudged=True;b.send("SESSION");deadline=time.monotonic()+3.0
            continue
        f=strict_fields(line,f"ST STATP {tag}",{"sample","part","total","end"})
        sample,part,n,end=(f.pop(x) for x in ("sample","part","total","end"))
        assert sample>0 and end==sample and line.endswith(f"end={sample}") and 0<=part<n==len(STAT_PARTS)
        if identity is None:identity,total=sample,n
        assert (sample,n)==(identity,total) and (part not in parts or parts[part]==f)
        parts[part]=f
    result={}
    for part in sorted(parts):
        assert parts[part].keys()==STAT_PARTS[part] and not result.keys()&parts[part].keys();result.update(parts[part])
    assert set("node mode online q0 q1 q2 reassembly tx rx retries rto1 rtobulk auth drop published acquired taken frozen waiting migration_bytes".split())<=result.keys(),result
    result["host_stat_nudged"]=int(nudged)
    return result

def validate_owner_masks(ledger,masks):
    assert len(masks) in (2,3) and all(m>=0 for m in masks)
    expected=[sum(1<<idx for idx,node in ledger.items() if i==node) for i in range(len(masks))]
    union=sum(1<<idx for idx in ledger)
    assert not any(masks[a]&masks[b] for a in range(len(masks)) for b in range(a+1,len(masks))),masks
    assert sum(masks)==union,(masks,union)
    assert masks==expected,(masks,expected)

def stats(values):
    if not values:return {"n":0}
    v=sorted(values);q=lambda n:v[max(0,math.ceil(n*len(v))-1)]
    return dict(n=len(v),mean_us=statistics.mean(v),p50_us=q(.5),p95_us=q(.95),max_us=v[-1])

def aggregate(rows):
    flows={}
    for r in rows:
        for f in r["flows"]:
            for src,page in zip(f["sources"],f["pages"]):
                k=f"{src+1}->{f['node']+1}";flows.setdefault(k,[]).append(page["elapsed_us"])
    local_max=[max(f["batch"]["acquired_us"] for f in r["flows"]) for r in rows]
    wall=[r["host_wall_us"] for r in rows];pages=sum(sum(len(f["pages"]) for f in r["flows"]) for r in rows)
    counters={}
    for r in rows:
        for d in r["delta"]:
            for k,v in d.items():counters[k]=counters.get(k,0)+v
    rates=[len(v)*4e6/sum(v) for v in flows.values() if sum(v)>0]
    fairness=sum(rates)**2/(len(rates)*sum(x*x for x in rates)) if rates else None
    cpu_summary=[]
    for i in range(len(rows[0].get("cpu",[]))):
        items=[r["cpu"][i] for r in rows];total=sum(x["total"] for x in items);idle=sum(x["idle"] for x in items)
        cpu_summary.append(dict(valid=all(x["valid"] for x in items),total_us=total,idle_us=idle,nonidle_pct=100*(total-idle)/total if total>0 and all(x["valid"] for x in items) else None,owner_us=sum(x["owner"] for x in items),wifi_us=sum(x["wifi"] for x in items)))
    return dict(fairness_jain_local_rate=fairness,cpu=cpu_summary,n=len(rows),pages=pages,flows={k:stats(v) for k,v in flows.items()},local_max=stats(local_max),host_wall=stats(wall),local_max_kib_s=pages*4e6/sum(local_max),host_kib_s=pages*4e6/sum(wall),counters=counters,dsync={k:stats([f["batch"][k] for r in rows for f in r["flows"] if f["mix"]]) for k in ("signal_us","lock_us","unlock_us")},note="local maximum is a lower bound on asynchronous pair/group wall, not synchronized radio throughput")

class Runner:
    def __init__(self,boards,pool,out,readback,summary):
        self.boards=boards;self.n=len(boards);self.pool=pool;self.out=out;self.readback=readback;self.summary=summary
        self.tag_lock=threading.Lock();self.tag=0;self.mode=None;self.epoch=None;self.owner={};self.version={};self.refs={}
    def next(self):
        with self.tag_lock:self.tag+=1;return self.tag
    def cmd(self,i,cmd,exact,timeout=3):
        b=self.boards[i];b.send(cmd);line=b.until(exact.encode(),timeout);assert line==exact,line
    def parallel(self,fn,items):
        jobs=[self.pool.submit(fn,x) for x in items]
        return [j.result() for j in jobs]
    def stat(self,i):
        b=self.boards[i]
        # Read-only STATP fresh tags, no business commands reissued.
        for attempt in range(4):
            tag=self.next();b.send(f"STATP {tag}")
            try:
                r=stat_parts(b,tag,self.readback if attempt==0 else 3)
                assert r["node"]==i+1 and r["online"]==1 and r["peers"]==r["caps"]==(((1<<self.n)-1)^(1<<i)),r
                return r
            except (TimeoutError,AssertionError):pass
        raise TimeoutError(f"node {i+1}: incomplete read-only snapshot")
    def settle(self):
        deadline=time.monotonic()+8
        while time.monotonic()<deadline:
            s=self.parallel(self.stat,range(self.n))
            if all(not any(x[k] for k in ("frozen","waiting","q0","q1","q2","reassembly")) for x in s):return s
            time.sleep(.05)
        raise TimeoutError("all-node quiescence not confirmed")
    def verify_owners(self,cohort,boundary):
        self.settle();tag=self.next()
        expected=[sum(1<<idx for idx,owner in self.owner.items() if owner==i) for i in range(self.n)]
        def query(i):
            b=self.boards[i]
            for attempt in range(2):
                b.send(f"OWNERS {tag}") # read-only, safe exact-tag re-observation
                try:
                    row=b.until(f"ST OWNERS {tag} ".encode(),self.readback if attempt==0 else 3)
                    v=strict_fields(row,f"ST OWNERS {tag}",{"node","mask"})
                    assert v.keys()=={"node","mask"} and v["node"]==i+1,v
                    return v["mask"]
                except TimeoutError:pass
            raise TimeoutError("missing OWNERS snapshot")
        actual=self.parallel(query,range(self.n))
        validate_owner_masks(self.owner,actual)
        self.summary.setdefault("owner_checks",[]).append(dict(cohort=cohort,boundary=boundary,tag=tag,expected=expected,actual=actual))
    def configure(self,mode):
        if mode==self.mode:return
        self.settle();tag=self.next()
        self.parallel(lambda i:self.cmd(i,f"OPT {tag} {mode}",f"ST OPT {tag} {mode} 1",10),range(self.n));self.mode=mode
    def allocate(self):
        # Six page set sufficient for all measured plans; fixed refs are not physical addresses.
        for index in range(6):
            i=index//2%self.n;b=self.boards[i];b.send(f"ALLOC {index}")
            row=b.until(f"ST ALLOC {index} ".encode(),10).split()
            assert len(row)==5 and row[:3]==["ST","ALLOC",str(index)]
            pg,gen=map(int,row[3:]);assert gen>0 and pg not in [x[0] for x in self.refs.values()]
            self.refs[index]=[pg,gen];self.owner[index]=i
            for p in range(self.n):
                if p!=i:self.cmd(p,f"REF {index} {pg} {gen}",f"ST REF {index}",10)
            self.fill(i,index,100)
    def fill(self,i,index,version):
        assert self.owner[index]==i
        tag=self.next();self.cmd(i,f"FILL {tag} {index} {version}",f"ST FILL {tag}",3);self.version[index]=version
    def take(self,job,version):
        i,off,width,sources,mix,sync,tag=job
        b=self.boards[i]
        begin=time.monotonic_ns()
        b.send(f"BENCH {tag} {width} {version} {mix} {off} {sync+1}")
        r=collect_case(b,tag,width,off,version,i,[self.refs[k][0] for k in range(off,off+width)],max(1,self.readback))
        r.update(sources=sources,mix=mix,syncpeer=sync,host_wall_us=(time.monotonic_ns()-begin)//1000)
        return r
    def batch(self,name,role,mode,variant,trace=False):
        self.configure(mode);p=plan_for(name,role,self.n)
        # Preparation moves are real, kept separately, never timing samples.
        prep=[]
        for dst,off,w,sources,mix,sync in p:
            for index,src in zip(range(off,off+w),sources):
                if self.owner[index]!=src:
                    old=self.owner[index];other=(src+1)%self.n
                    prep.append(self.take((src,index,1,[old],0,other,self.next()),self.version[index]))
                    self.owner[index]=src;self.version[index]+=1
                    self.settle()
        selected=[(idx,src) for _,off,w,sources,_,_ in p for idx,src in zip(range(off,off+w),sources)]
        version=max(self.version[idx] for idx,src in selected)
        for idx,src in selected:
            if self.version[idx]!=version:self.fill(src,idx,version)
        before=self.settle()
        if trace:self.parallel(lambda i:self.cmd(i,"ARM","ST ARMED"),range(self.n))
        jobs=[(*j,self.next()) for j in p]
        t=time.monotonic_ns();flows=self.parallel(lambda j:self.take(j,version),jobs);wall=(time.monotonic_ns()-t)//1000
        after=self.settle();published=[0]*self.n
        for dst,off,w,sources,mix,sync in p:
            for index,src in zip(range(off,off+w),sources):
                assert self.owner[index]==src and dst!=src
                self.owner[index]=dst;self.version[index]=version+1;published[dst]+=1
        delta=[]
        for i,(a,b) in enumerate(zip(before,after)):
            assert a["mode"]==b["mode"]==mode
            d={k:b[k]-a[k] for k in a.keys()&b.keys()-GAUGES}
            assert all(v>=0 for v in d.values()) and d["auth"]==0 and d["published"]==published[i],(i,d,published)
            delta.append(d)
        cpu=[]
        for a,b in zip(before,after):
            dt=b.get("cpu_total",0)-a.get("cpu_total",0);idle=b.get("cpu_idle",0)-a.get("cpu_idle",0)
            valid=a.get("cpu_valid")==b.get("cpu_valid")==1 and 0<=idle<=dt and dt>0
            cpu.append(dict(valid=valid,total=dt,idle=idle,owner=b.get("cpu_owner",0)-a.get("cpu_owner",0),wifi=b.get("cpu_wifi",0)-a.get("cpu_wifi",0),other=b.get("cpu_other",0)-a.get("cpu_other",0)))
        return dict(cpu=cpu,workload=name,role=role,mode=mode,variant=variant,flows=flows,host_wall_us=wall,delta=delta,prep=prep,before=before,after=after)
    def checkpoint(self):
        self.summary["state"]=dict(epoch=self.epoch,roster=self.n,tag=self.tag,mode=self.mode,owner=self.owner,versions=self.version,refs=self.refs,identities=[hashlib.sha256(b.mac.encode()).hexdigest() for b in self.boards])
        (self.out/"summary.json").write_text(json.dumps(self.summary,indent=2)+"\n",encoding="utf8")
    def start(self):
        self.epoch=time.time_ns()//1000000
        pmk=secrets.token_hex(16);keys={(a,b):secrets.token_hex(16) for a in range(self.n) for b in range(a+1,self.n)}
        for i in range(self.n):
            peers=[j for j in range(self.n) if j!=i]
            if self.n==2:
                a=peers[0];cmd=f"RUN2 {i+1} {self.boards[a].mac} {pmk} {keys[tuple(sorted((i,a)))]} {self.epoch+i}"
            else:
                a,b=peers;cmd=f"RUN3 {i+1} {self.boards[a].mac} {self.boards[b].mac} {pmk} {keys[tuple(sorted((i,a)))]} {keys[tuple(sorted((i,b)))]} {self.epoch+i}"
            self.boards[i].send(cmd)
            self.boards[i].until(f"ST RTREADY {i+1}".encode(),20)
            time.sleep(.7)
        del pmk,keys
        for i in range(self.n):
            self.boards[i].until(f"ST STATE {i+1} 1".encode(),30)
            self.cmd(i,"ROSTER",f"ST ROSTER node={i+1} count={self.n}")
        for _ in range(3):
            self.parallel(lambda i:self.cmd(i,"SESSION",f"ST SESSION node={i+1} epoch={self.epoch+i} mode=0 live=1"),range(self.n))
            time.sleep(.5)
        for i in range(self.n):
            self.cmd(i,f"GEN {self.epoch+10}","ST GEN")
            self.cmd(i,"DEFINE","ST DEFINE")
        self.configure(0);self.allocate();self.settle()
    def resume(self,prior):
        assert prior["result"] in ("PASS","SMOKE_PASS")
        x=prior["state"]
        assert x["roster"]==self.n
        assert x["identities"]==[hashlib.sha256(b.mac.encode()).hexdigest() for b in self.boards]
        self.epoch,self.tag,self.mode=x["epoch"],x["tag"],x["mode"]
        for k,attr in (("owner","owner"),("versions","version"),("refs","refs")):
            setattr(self,attr,{int(i):v for i,v in x[k].items()})
        self.parallel(lambda i:self.cmd(i,"SESSION",f"ST SESSION node={i+1} epoch={self.epoch+i} mode={self.mode} live=1"),range(self.n));self.parallel(lambda i:self.cmd(i,"ROSTER",f"ST ROSTER node={i+1} count={self.n}"),range(self.n));self.settle()
    def run(self,args,prior=None):
        if prior:self.resume(prior)
        else:self.start()
        for name in args.matrix:
            self.verify_owners(name,"before")
            out=dict(rows=[],warm_rows=[],variants=args.modes,warm_batches_each_epoch=(args.warm_batches if name=="single" else 0))
            self.summary["cohorts"][name]=out;counts=[0,0];prior_variant=None
            for v in abba_batches(args.batches,args.block):
                if name=="single" and args.warm_batches and prior_variant!=v:
                    # Prepare a stationary receipt history with consecutive
                    # natural transfers through all three nodes. Warm cases
                    # are real verified operations, never measured rows.
                    for _ in range(args.warm_batches):
                        wr=self.batch("single",self.owner[0],args.modes[v],v)
                        out["warm_rows"].append(wr)
                    self.checkpoint()
                prior_variant=v
                r=self.batch(name,counts[v]%(2 if name in TWO_NODE else 3),args.modes[v],v)
                counts[v]+=1;out["rows"].append(r)
                if sum(counts)%10==0:self.checkpoint();print(name,counts,flush=True)
            assert counts==[args.batches,args.batches]
            out["aggregate"]=[aggregate([r for r in out["rows"] if r["variant"]==v]) for v in (0,1)]
            self.verify_owners(name,"after")
            self.summary["completed"].append(name);self.checkpoint()
            if name==args.stop_after:break
        # Independent bounded trace probes, never performance samples.
        for name in args.trace:
            if name not in self.summary["completed"]:continue
            for variant in (0,1):
                self.configure(args.modes[variant]);self.settle()
                row=self.batch(name,0,args.modes[variant],variant,trace=True)
                def dump(i):
                    b=self.boards[i];b.trace_lines=[]
                    try:
                        b.send("DUMP");b.until(b"ST END ",40)
                        return trace_records(b.trace_lines)
                    finally:b.trace_lines=None
                traces=self.parallel(dump,range(self.n))
                self.summary.setdefault("trace_cases",[]).append(dict(name=name,variant=variant,row=row,traces=traces,stages=trace_local_stages(row,traces),valid=all(t["valid"] for t in traces)));self.checkpoint()

def mode_value(text):
    try:value=int(text,0)
    except ValueError:raise argparse.ArgumentTypeError("mode must be an integer")
    if value<0 or value&~8191 or ((value&512) and not (value&32)):
        raise argparse.ArgumentTypeError("unknown mode bits or A2 without bit32")
    return value

def trace_records(lines):
    r=[];f=[];ends={};malformed=0
    for line in lines:
        if line.startswith(("R ","F ")):
            try:
                fields=[int(x) for x in line.split()[1:]]
                assert len(fields)==(5 if line[0]=="R" else 8) and all(0<=x<=0xffffffff for x in fields)
                (r if line[0]=="R" else f).append(fields)
            except (ValueError,AssertionError):malformed+=1
        elif line.startswith(("ST END ","ST FLOW_END ")):
            prefix="ST END" if line.startswith("ST END ") else "ST FLOW_END"
            try:
                assert prefix not in ends
                ends[prefix]=strict_fields(line,prefix,{"events","overflow"})
            except (ValueError,AssertionError):malformed+=1
    valid=not malformed and len(ends)==2 and all(ends[p]["overflow"]==0 and ends[p]["events"]==len(rows) for p,rows in (("ST END",r),("ST FLOW_END",f)))
    return dict(valid=bool(valid),short=r,flow=f,ends=ends,malformed=malformed)

def trace_local_stages(row,traces):
    """Join public WFT page/txn/source with WST txn and app page markers.
    Only relative to one requester MCU; source RF timing is not inferred.
    Request/publish may not be present in a dropped trace. Omit unknown stages."""
    out=[]
    for flow in row["flows"]:
        tr=traces[flow["node"]]
        if not tr["valid"]:continue
        start=flow["batch"]["begin_us"]&0xffffffff
        at=lambda t:(t-start)&0xffffffff
        bound=flow["batch"]["acquired_us"]+1000
        short=[r for r in tr["short"] if at(r[0])<=bound]
        ft=[r for r in tr["flow"] if at(r[0])<=bound]
        for page in flow["pages"]:
            pg=page["page"];tag=flow["tag"]
            requests=[f for f in ft if f[1]==15 and f[6]==pg]
            publishes=[f for f in ft if f[1]==16 and f[6]==pg]
            if not requests or len(publishes)!=1:continue
            pub=publishes[0];ids={x[5] for x in requests}
            if pub[5] not in ids:continue
            txn=pub[5];typ=requests[0][2];data_type=pub[2]
            def ts(event,type_,transaction):
                return sorted(at(r[0]) for r in short if r[1]==event and r[2]==type_ and r[3]==transaction)
            def marker(event):
                return sorted(at(r[0]) for r in short if r[1]==event and r[3]==tag and r[4]==pg)
            app,done=marker(1),marker(15)
            q=ts(2,typ,txn);submit=ts(3,typ,txn)
            rx=ts(5,data_type,txn);dispatch=ts(6,data_type,txn)
            values=dict(node=flow["node"]+1,page=pg,txn=txn,generation=pub[7],route_sources=[x[3] for x in requests],
                        request_observed_us=[at(x[0]) for x in requests],publication_us=at(pub[0]),
                        app_us=app,callback_us=done,enqueue_us=q,submit_us=submit,transfer_rx_us=rx,transfer_dispatch_us=dispatch,
                        request_hmac_us=[r[4] for r in short if r[1]==9 and r[2]==typ and r[3]==txn],
                        transfer_hmac_us=[r[4] for r in short if r[1]==10 and r[2]==data_type and r[3]==txn])
            if app and q and app[0]<=q[0]:values["app_queue_us"]=q[0]-app[0]
            if q and submit and q[0]<=submit[0]:values["queue_submit_us"]=submit[0]-q[0]
            if submit and rx and submit[0]<=rx[0]:values["submit_first_rx_us"]=rx[0]-submit[0]
            if rx and at(pub[0])>=rx[0]:values["first_rx_publish_us"]=at(pub[0])-rx[0]
            if done and done[-1]>=at(pub[0]):values["publish_callback_us"]=done[-1]-at(pub[0])
            out.append(values)
    return out

def args():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("identity_dir",type=Path);p.add_argument("out",type=Path)
    p.add_argument("--ports",nargs=3,required=True)
    p.add_argument("--nodes",type=int,choices=(2,3),default=3)
    p.add_argument("--run",action="store_true");p.add_argument("--smoke",action="store_true")
    p.add_argument("--batches",type=int,default=100);p.add_argument("--block",type=int,default=10)
    p.add_argument("--readback-ms",type=int,default=250)
    p.add_argument("--warm-batches",type=int,default=0,help="single workload only: real unmeasured natural rotation batches per contiguous mode epoch; e.g.18 for receipt saturation")
    p.add_argument("--modes",nargs=2,type=mode_value,default=[80,1104],metavar="MODE")
    p.add_argument("--matrix",type=lambda s:s.split(","),default=list(WORKLOADS))
    p.add_argument("--trace",type=lambda s:s.split(","),default=[],help="one separate bounded trace probe per completed mode/workload")
    p.add_argument("--stop-after");p.add_argument("--resume-state",type=Path)
    a=p.parse_args()
    assert len(set(a.ports))==3 and 0<a.block<=a.batches and (a.smoke or a.batches>=100)
    assert 0<=a.warm_batches<=1000 and 100<=a.readback_ms<=2700 and a.matrix and len(set(a.matrix))==len(a.matrix) and set(a.matrix)<=set(WORKLOADS) and set(a.trace)<=set(a.matrix)
    assert all(not (mode&512) or (mode&32) for mode in a.modes),"A2 bit512 requires A bit32"
    assert a.nodes==3 or set(a.matrix)<=TWO_NODE,"2-node only fixed/bidi workloads"
    assert not a.stop_after or a.stop_after in a.matrix
    assert not a.resume_state or a.run
    return a

def main(a=None):
    a=a or args()
    spec=importlib.util.spec_from_file_location("board_helper",Path(__file__).resolve().parents[1]/"short_latency"/"run_dual.py")
    helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)
    class SafeBoard(helper.Board):
        # Never log/write private command args; strip all MAC-like values from observed output.
        trace_lines=None
        def send(self,text):
            self.commands.write(json.dumps(dict(t=time.monotonic_ns(),command="RUN [redacted]" if text.startswith(("RUN3 ","RUN2 ")) else text))+"\n");self.commands.flush()
            payload=text.encode()+b"\n"
            assert self.h.write(payload)==len(payload),"partial serial write; no resend"
            self.h.flush()
        def until(self,prefix,tmo=20):
            deadline=time.monotonic()+tmo
            while time.monotonic()<deadline:
                while b"\n" not in self.buf and time.monotonic()<deadline:self.buf+=self.h.read(max(1,self.h.in_waiting))
                if b"\n" not in self.buf:break
                row,self.buf=self.buf.split(b"\n",1);row=row.rstrip(b"\r")
                safe=re.sub(rb"(?i)\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b|\b[0-9a-f]{12}\b|\b[0-9a-f]{32}\b",b"[redacted]",row)
                self.log.write(safe+b"\n");self.log.flush()
                if self.trace_lines is not None:self.trace_lines.append(safe.decode(errors="replace"))
                if any(x in row for x in (b"ST FAIL",b"panic'ed",b"assert failed",b"Guru Meditation")):raise RuntimeError(self.port+" firmware failure: "+safe.decode(errors="replace"))
                if row.startswith(prefix):
                    if prefix==b"ST READY":assert row==b"ST READY manual=1 flash=none",safe
                    return row.decode()
            raise TimeoutError(self.port+" waiting for "+prefix.decode())
        def attach_live(self):
            self.log=(self.out/(self.port+".log")).open("ab");self.buf=b"";self.h=self.open()
        def close(self):
            self.commands.close();super().close()
    a.out.mkdir(parents=True,exist_ok=False)
    boards=[SafeBoard(x,helper.identity_ref(x,a.identity_dir),a.out) for x in a.ports]
    assert len(set(b.mac for b in boards))==3
    for b in boards:b.commands=(a.out/(b.port+"-commands.jsonl")).open("w",encoding="utf8")
    summary=dict(result="NOT_RUN",warm_batches=a.warm_batches,roster=a.nodes,third_idle=a.nodes==2,modes=a.modes,readback_ms=a.readback_ms,batches=a.batches,cohorts={},completed=[])
    runner=None
    try:
        with cf.ThreadPoolExecutor(3) as ex:
            runner=Runner(boards[:a.nodes],ex,a.out,a.readback_ms/1000,summary)
            prior=json.loads(a.resume_state.read_text(encoding="utf8")) if a.resume_state else None
            if prior:runner.parallel(lambda i:boards[i].attach_live(),range(a.nodes))
            else:runner.parallel(lambda i:boards[i].reset(),range(3))
            if a.nodes==2 and not prior:summary["idle_node_ready"]=True
            summary["result"]="MANUAL_IDLE"
            if a.run:
                runner.run(a,prior);summary["result"]="SMOKE_PASS" if a.smoke else "PASS"
    except Exception as e:
        summary.update(result="FAIL",error=type(e).__name__,detail=str(e));raise
    finally:
        if runner:runner.checkpoint()
        for b in boards:b.close()
if __name__=="__main__":main()
