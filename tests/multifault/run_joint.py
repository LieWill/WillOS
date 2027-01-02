"""Same-image C61 multi-fault / multi-fragment / FIFO / scheduler / bundle A/B.
No Flash operations. All arming/operations are explicit and single-shot.
Real timing cohorts demand >=100 batches per variant unless --smoke is set.
"""
if not __debug__:
    raise SystemExit("Assertions are required")
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import hashlib
import threading
import math
from pathlib import Path
import re
import secrets
import statistics
import time
from run_multifault import serial_helper, Link, metrics
from safe_exchange import Exchange, last_observed
from cached_exchange import CachedExchange

# (multi_fragment, policy, FIFO, control_bundle)
OFF=(0,0,0,0)
INTERLEAVE=(1,0,0,0)
BURST=(1,1,0,0)
ADAPTIVE=(1,2,0,0)
FIFO=(1,0,1,0)
BUNDLE=(1,0,0,1)
JOINT=(1,2,1,1)
OFF,INTERLEAVE,BURST,ADAPTIVE,FIFO,BUNDLE,JOINT=[x+(0,0,0) for x in (OFF,INTERLEAVE,BURST,ADAPTIVE,FIFO,BUNDLE,JOINT)]
REFERENCE=JOINT
NEW=(1,3,1,1,1,1,40)
# Workload = single page, two parallel page faults, two nodes each requesting
# distinct remote pages, mixed sync, two reader scopes sharing one page.
MATRIX={
    "single":("single",OFF,INTERLEAVE),
    "dual":("dual",OFF,INTERLEAVE),
    "bidi":("bidi",OFF,INTERLEAVE),
    "mixed":("mixed",OFF,INTERLEAVE),
    "fifo":("dual",INTERLEAVE,FIFO),
    "burst":("dual",INTERLEAVE,BURST),
    "adaptive":("dual",INTERLEAVE,ADAPTIVE),
    "bundle":("mixed",INTERLEAVE,BUNDLE),
    "shared":("shared",OFF,INTERLEAVE),
    "seq":("seq",OFF,INTERLEAVE),
    "fault":("fault_mode",OFF,OFF),
    "joint_single":("single",OFF,JOINT),
    "joint_dual":("dual",OFF,JOINT),
    "joint_bidi":("bidi",OFF,JOINT),
    "joint_mixed":("mixed",OFF,JOINT),
    "v3_single":("single",REFERENCE,NEW),
    "v3_dual":("dual",REFERENCE,NEW),
    "v3_bidi":("bidi",REFERENCE,NEW),
    "v3_mixed":("mixed",REFERENCE,NEW),
    "v3_bidi_gate":("bidi",REFERENCE,(1,3,1,1,0,0,0)),
    "v3_wake":("dual",REFERENCE,(1,2,1,1,1,0,0)),
    "v3_fast":("single",REFERENCE,(1,2,1,1,0,1,0)),
    "v3_single_off":("single",OFF,NEW),
    "v3_bidi_off":("bidi",OFF,NEW),
    "v3_feedback":("bidi",REFERENCE,(1,2,1,1,0,0,40)),
}


def abba_batches(n, block):
    """Yield exact equally sized variant counts, with no post-hoc exclusions."""
    assert n>=1 and block>=1
    left=n
    while left:
        k=min(block,left//2)
        if k:
            yield from [0]*k+[1]*k+[1]*k+[0]*k
            left-=2*k
        else:
            yield 0
            yield 1
            left-=1


class FastLink(Link):
    pace=.008
    cached_readback_ms=2700
    live_session=False
    fatal_disconnect=False

    def event(self,kind,**fields):
        super().event(kind,**fields)
        if self.live_session and kind in ("usb_read_error","usb_reopened"):
            self.fatal_disconnect=True
            with self.cv:self.cv.notify_all()

    def wait(self,pattern,after=0,timeout=48):
        # After verified arming, a serial reopen can't prove that the same
        # volatile runtime/session survived; fail before any next business.
        deadline=time.monotonic()+timeout;rx=re.compile(pattern)
        with self.cv:
            while True:
                if self.fatal_disconnect:raise RuntimeError(f"{self.label} disconnected during live session")
                for row in self.data[after:]:
                    if any(x in row for x in ("FULL FAIL","Guru Meditation","assert failed","abort()")):
                        raise RuntimeError(f"{self.label}: {row}")
                    if m:=rx.search(row):return m
                remaining=deadline-time.monotonic()
                if remaining<=0:raise TimeoutError(pattern)
                self.cv.wait(min(1,remaining))


    def send(self,x):
        # Previous generic fixture had 250 ms blanket sleep per command.
        # Every result now has an exact sequence/part; modest fixed host-only
        # pacing is enough. Never repeat a partial or uncertain command.
        time.sleep(self.pace)
        if self.fatal_disconnect:raise RuntimeError(f"{self.label} disconnected during live session")
        with self.cv:n=len(self.data)
        payload=(x+"\n").encode()
        safe="RUN [private session configuration redacted]" if x.startswith("RUN ") else x
        self.event("send_begin",command=safe,expected_bytes=len(payload),after_line=n)
        written=self.h.write(payload);self.h.flush()
        self.event("send_done",command=safe,written=written)
        assert written==len(payload),f"{self.label}: partial serial write"
        return n

    def attach_live(self):
        # No reset and no ROM command: resume only a previously verified live
        # fixture session, then prove its volatile epoch and sequence identity.
        assert any(x.device==self.p and (x.vid,x.pid)==(0x303a,0x1001) for x in serial_helper.comports())
        self.h=self.mk()
        self.thread=threading.Thread(target=self.reader,daemon=True);self.thread.start()

    def handle(self,raw):
        row=raw.decode("utf8","replace").strip()
        if not row:return
        for key in self.hide:
            row=re.sub(re.escape(key),"[redacted]",row,flags=re.IGNORECASE)
        row=re.sub(r"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b","[device redacted]",row)
        if row.startswith("RUN "):row="[private session configuration redacted]"
        with self.cv:
            self.data.append(row);self.log.write(row+"\n");self.log.flush();self.cv.notify_all()
        if any(x in row for x in ("FULL FAIL","FULL MFREADY","FULL ONLINE","FULL OFFLINE","Guru Meditation","assert failed","abort()")):
            print(self.label,row,flush=True)


def cached_readback_after(kind, ms):
    """An early LAST is read-only, queued behind the original command on the
    board's single command loop. Each link still waits for the full exact
    envelope before sending anything else. Slow paths remain conservative."""
    if kind in (2,5):return ms/1000 # SET/SET1 and tagged STAT
    if kind==3:return max(1000,ms)/1000 # multiworker BCASE
    return max(2700,ms)/1000 # PROFILE may wait for quiescence; other setup


def grouped(l, command, markers, *, timeout=45, flush_after=2.7, cache=None):
    if cache is not None:
        x=CachedExchange(l,command,*cache,timeout=timeout,flush_after=cached_readback_after(cache[0],l.cached_readback_ms))
        return [metrics(row) for row in x.read(markers)]
    x=Exchange(l,command,timeout=timeout,flush_after=flush_after)
    rows=[metrics(x.wait(m)) for m in markers];x.finish();return rows


def aggregate(rows,workload):
    def stats(vals):
        assert vals
        q=lambda p:sorted(vals)[max(0,math.ceil(len(vals)*p)-1)]
        return dict(n=len(vals),mean_us=statistics.mean(vals),p50_us=statistics.median(vals),p95_us=q(.95),min_us=min(vals),max_us=max(vals))
    scopes=[max(c["case"]["us"] for c in r["cases"]) for r in rows]
    joint=[max(c["case"]["joint_us"] for c in r["cases"]) for r in rows]
    wall=[r["host_wall_us"] for r in rows]
    pages=sum(r["pages"] for r in rows)
    sig=[c["mix"]["signal_us"] for r in rows for c in r["cases"] if c["mix"]]
    lock=[c["mix"]["lock_us"] for r in rows for c in r["cases"] if c["mix"] and c["mix"]["mix"]==2]
    unlock=[c["mix"]["unlock_us"] for r in rows for c in r["cases"] if c["mix"] and c["mix"]["mix"]==2]
    def counter(key):
        return sum(sum(r["delta"][j][key] for j in (0,1)) for r in rows)
    cpu=[]
    for node in (0,1):
        td=sum(r["cpu"][node]["total_delta"] for r in rows)
        idle=sum(r["cpu"][node]["idle_delta"] for r in rows)
        valid=all(r["cpu"][node]["valid"] for r in rows)
        cpu.append(dict(valid=valid,nonidle_pct=100*(td-idle)/td if valid and td else None,total_delta_us=td,idle_delta_us=idle,owner_delta_us=sum(r["cpu"][node]["owner_delta"] for r in rows) if all(r["cpu"][node]["owner_delta"] is not None for r in rows) else None,wifi_delta_us=sum(r["cpu"][node]["wifi_delta"] for r in rows) if all(r["cpu"][node]["wifi_delta"] is not None for r in rows) else None))
    stages=[w["stage_us"] for r in rows for c in r["cases"] for w in c["workers"] if "stage_us" in w]
    stage_summary={k:stats([x[k] for x in stages]) for k in stages[0]} if stages else {}
    new_keys=("bidi_defers","fast_admit","fast_skip","tail_trials","tail_no_room","tail_no_candidate","tail_guarded","tail_packed")
    new_stats={k:counter(k) for k in new_keys if all(k in d for r in rows for d in r["delta"])}
    wake_stats={k:sum(c.get("multi",{}).get(k,0) for r in rows for c in r["cases"]) for k in ("early_batches","early_workers")}
    return dict(n=len(rows),pages=pages,stage_summary=stage_summary,new_stats=new_stats,wake_stats=wake_stats,scope_local_max=stats(scopes),joint_local_max=stats(joint),host_observed_wall=stats(wall),
                local_duration_pages_per_s=pages*1e6/sum(scopes),
                host_observed_pages_per_s=pages*1e6/sum(wall),
                first_touch=stats([w["first_us"] for r in rows for c in r["cases"] for w in c["workers"]]),
                signal=stats(sig) if sig else None,lock=stats(lock) if lock else None,unlock=stats(unlock) if unlock else None,
                frames=counter("tx"),retries=counter("retries"),rto_single=counter("rto1"),rto_bulk=counter("rtobulk"),
                data_tx=counter("data_tx"),acquire_submits=counter("acquired"),overlap_starts=counter("overlap"),rx_drops=counter("drops"),
                multifrag_interleaves=counter("interleave"),pressure_events=counter("pressure"),bundle_tx=counter("bundle_tx"),
                bundle_tail=counter("bundle_tail"),fifo_turns=counter("fifo_turns"),fifo_reordered=counter("fifo_reordered"),fifo_deferred=counter("fifo_deferred"),cpu=cpu,
                heap_after_last=[[rows[-1]["after"][i]["net"][k] for k in ("int_free","int_low","int_large","psram_free","psram_low","psram_large")] for i in (0,1)],
                note="for bidi max of per-node durations is only a lower bound on pair wall; no absolute MCU times subtracted")


class Runner:
    def __init__(self,args,links,pool,summary):
        self.args=args;self.links=links;self.pool=pool;self.summary=summary
        self.sid=0;self.seq=[0,0];self.version=100;self.refs={};self.pages=[]
        self.profile=None;self.epoch=None

    def pair(self,fn):
        futures=[self.pool.submit(fn,i) for i in (0,1)]
        return [f.result() for f in futures]

    def new_sid(self):
        self.sid+=1;return self.sid

    def stats(self):
        sid=self.new_sid()
        def sample(i):
            node=i+1
            cpu,extra,adv,net=grouped(self.links[i],f"STAT {sid}",[
                rf"^FULL MFCPU sid={sid} node={node} .* wifi_n=\d+$",
                rf"^FULL MFSTAT sid={sid} node={node} .* fifo_deferred=\d+$",
                rf"^FULL MFADV sid={sid} node={node} .* tail_packed=\d+$",
                rf"^FULL NET sid={sid} node={node} .* psram_large=\d+$"],cache=(5,sid))
            assert net["sid"]==extra["sid"]==adv["sid"]==cpu["sid"]==sid
            return dict(cpu=cpu,extra=extra,adv=adv,net=net)
        return self.pair(sample)

    def quiescent_stats(self):
        # Reliable TAKEN receipt drain can take multiple retransmission
        # intervals. Re-observe read-only state with a bounded wall deadline,
        # never re-issue a business operation or discard its retries.
        start=time.monotonic_ns();deadline=time.monotonic()+5.0;attempts=0
        while time.monotonic()<deadline:
            attempts+=1;s=self.stats()
            if all(r["net"]["frozen"]==r["net"]["waiting"]==r["extra"]["reassembly_used"]==0 for r in s):
                elapsed=(time.monotonic_ns()-start)//1000
                for r in s:r.update(quiescent_wait_us=elapsed,quiescent_samples=attempts)
                return s
            time.sleep(.05)
        raise RuntimeError("source receipt/wait still live after bounded 5s observations")

    def configure(self,profile):
        # The board applies FIFO before early_wake. When leaving an active
        # early-wake profile, disable that dependency under the CURRENT FIFO
        # first. Both tagged confirmations must arrive before the next step.
        # No network/application benchmark case runs between the steps.
        if self.profile==profile:return
        if self.profile is not None and self.profile[4] and not profile[2]:
            intermediate=self.profile[:4]+(0,)+self.profile[5:]
            self._configure_once(intermediate)
        self._configure_once(profile)

    def _configure_once(self,profile):
        self.quiescent_stats()
        sid=self.new_sid();cmd="PROFILE %u %u %u %u %u %u %u %u"%(sid,*profile)
        def set_one(i):
            r=grouped(self.links[i],cmd,[rf"^FULL MFPROFILE sid={sid} node={i+1} .* peer_bundle=\d+$"],timeout=10,cache=(4,sid))[0]
            assert (r["multi"],r["policy"],r["fifo"],r["bundle"],r["early"],r["fast"],r["floor"])==profile and r["peer_multifrag"]==r["peer_bundle"]==1,r
            return r
        self.summary["profiles"].append(self.pair(set_one));self.profile=profile

    def ref(self,p):
        return f"{p}:{self.refs[p]}"

    def init(self,i,pages,version):
        prefix="SET1" if len(pages)==1 else "SET"
        cmd=f"{prefix} {version} "+" ".join(self.ref(p) for p in pages)
        r=grouped(self.links[i],cmd,[rf"^FULL MFSET node={i+1} status=-?\d+ ver={version} .* us=\d+$"],cache=(2,version))[0]
        assert r["status"]==r["errors"]==0 and r["words"]==1024*len(pages) and r["ver"]==version,r
        return r

    def case(self,i,mode,mix,pages,version):
        self.seq[i]+=1;seq=self.seq[i]
        cmd=f"BCASE {seq} {mode} {mix} {version} {self.ref(pages[0])} {self.ref(pages[-1])}"
        width=1 if mode==5 else 2
        markers=[rf"^FULL MFCASE seq={seq} mode={mode} mix={mix} .* expected_pc=[0-9a-f]+$"]
        markers.extend(rf"^FULL MFWORK seq={seq} worker={j} .* resume_at=\d+$" for j in range(width))
        markers.append(rf"^FULL MFMULTI seq={seq} .* early_workers=\d+$")
        if mix:markers.append(rf"^FULL MFMIX seq={seq} mix={mix} .* unlock_us=\d+$")
        rows=grouped(self.links[i],cmd,markers,cache=(3,seq))
        c=rows[0];work=rows[1:1+width];m=rows[1+width];mixrow=rows[-1] if mix else None
        assert c["width"]==width and c["idle_deny"]==c["parked_deny"]==1 and c["stores"]==0 and c["pc"]==c["expected_pc"]!=0,c
        assert c["loads"]==width+(mode==4) and c["restores"]==width,c
        assert m["faults"]==width+(mode==4) and m["restores"]==width and m["denied"]==(mode==4),m
        assert m["acquisitions"]==(1 if mode==3 else width),m
        assert m["fifo_waiter_timeouts"]==0,m
        if mode==3:assert m["coalesced"]>=1,m
        for j,w in enumerate(work):
            denied=(mode==4 and j==0)
            p=pages[j] if len(pages)>1 else pages[0]
            assert w["seq"]==seq and w["worker"]==j and w["page"]==p,w
            assert w["errors"]==w["escaped"]==0 and w["words"]==1024 and w["after"]==(0 if denied else 1024) and w["checks"]>0 and w["checks"]==w["grant_ok"],w
            assert (w["status"]!=0 if denied else w["status"]==0),w
            assert 0<=c["gate_us"]<=w["began_us"]<=w["first_at_us"]<=w["end_us"]<=c["us"],w
            assert w["first_at_us"]-w["began_us"]==w["first_us"],w
            if not denied:
                assert w["timing_valid"]==1,w
                times=[w[k] for k in ("ready_at","notify_at","sched_at","pma_at","resume_at")]
                w["stage_us"]={k:(b-a)&0xffffffff for k,a,b in zip(("ready_notify","notify_sched","sched_pma","pma_resume"),times,times[1:])}
                w["stage_us"]["ready_resume"]=(times[-1]-times[0])&0xffffffff
                assert sum(w["stage_us"][k] for k in ("ready_notify","notify_sched","sched_pma","pma_resume"))==w["stage_us"]["ready_resume"]<=w["first_us"],w
        if mix:
            assert mixrow["sig_rc"]==0 and mixrow["sig_state"]==2,mixrow
            if mix==2:assert mixrow["lock_rc"]==mixrow["unlock_rc"]==0 and mixrow["lock_state"]==3 and mixrow["unlock_state"]==4,mixrow
        return dict(node=i+1,case=c,workers=work,multi=m,mix=mixrow)

    def trace_arm(self):
        sid=self.new_sid()
        self.pair(lambda i:grouped(self.links[i],f"TRACEARM {sid}",[rf"^FULL MFTRACE_ARM sid={sid} node={i+1}$"]))
        return sid

    def trace_dump(self,sid):
        def dump(i):
            x=Exchange(self.links[i],f"TRACEDUMP {sid}",timeout=80,flush_after=15)
            x.wait(rf"^FULL MFTRACE_DONE sid={sid} node={i+1}$")
            ends=[metrics(x.wait(rf"^FULL MFTRACE_END sid={sid} node={i+1} kind={k} .*")) for k in (0,1)]
            x.finish()
            rows=[metrics(s) for s in self.links[i].data[x.after:x.last_index+1] if s.startswith(f"FULL MFTRACE sid={sid} node={i+1} ")]
            valid=True
            for k,e in enumerate(ends):
                items=[z for z in rows if z["kind"]==k]
                valid=valid and len(items)==e["count"] and [z["index"] for z in items]==list(range(e["count"])) and e["dropped"]==0
            return dict(valid=bool(valid),ends=ends,events=rows)
        return self.pair(dump)

    def batch(self,workload,direction,profile,variant,*,trace=False,guard=None):
        if workload=="fault_mode":workload="seq" if variant==0 else "dual"
        self.version+=1;v=self.version;p=self.pages
        self.configure(profile)
        if workload=="bidi":
            modes=[(0,1,0,p[2:4]),(1,1,0,p[0:2])]
            self.pair(lambda i:self.init(i,p[2*i:2*i+2],v))
            expected=[2,2]
        else:
            target=direction;source=1-target
            if workload in ("single","shared"):
                seed=p[0:1]
            else:seed=p[0:2]
            self.init(source,seed,v)
            mode=guard if guard is not None else {"single":5,"dual":1,"mixed":1,"shared":3,"seq":0}[workload]
            casepages=[seed[0],seed[0]] if mode==3 else seed
            modes=[(target,mode,2 if workload=="mixed" else 0,casepages)]
            expected=[0,0];expected[target]=len(seed)
        before=self.quiescent_stats()
        tid=self.trace_arm() if trace else None
        wall0=time.monotonic_ns()
        jobs=[self.pool.submit(self.case,i,mode,mix,refs,v) for i,mode,mix,refs in modes]
        cases=[job.result() for job in jobs]
        wall=(time.monotonic_ns()-wall0)//1000
        after=self.quiescent_stats()
        if trace:
            tracelog=self.trace_dump(tid)
        delta=[];cpu=[]
        for i in (0,1):
            b,a=before[i],after[i]
            ds={k:a["net"][k]-b["net"][k] for k in ("tx","rx","retries","auth_fail","drops","acquired","published","taken","data_tx")}
            ds.update({k:a["extra"][k]-b["extra"][k] for k in ("rto1","rtobulk","busy","sdkbusy","interleave","overlap","pressure","bundle_tx","bundle_tail","bundle_rx","bundle_items_tx","bundle_items_rx","fifo_turns","fifo_reordered","fifo_deferred")})
            ds.update({k:a["adv"][k]-b["adv"][k] for k in ("bidi_defers","fast_admit","fast_skip","tail_trials","tail_no_room","tail_no_candidate","tail_guarded","tail_packed")})
            assert all(x>=0 for x in ds.values()),ds
            assert ds["auth_fail"]==0 and ds["published"]==expected[i],(ds,expected)
            delta.append(ds)
            t=a["cpu"]["total"]-b["cpu"]["total"];idle=a["cpu"]["idle"]-b["cpu"]["idle"]
            valid=bool(a["cpu"]["valid"] and b["cpu"]["valid"] and 0<=idle<=t and t>0)
            cpu.append(dict(valid=valid,total_delta=t,idle_delta=idle,other_delta=a["cpu"]["other"]-b["cpu"]["other"],owner_delta=a["cpu"]["owner_us"]-b["cpu"]["owner_us"] if a["cpu"]["owner_n"]==b["cpu"]["owner_n"]==1 else None,wifi_delta=a["cpu"]["wifi_us"]-b["cpu"]["wifi_us"] if a["cpu"]["wifi_n"]==b["cpu"]["wifi_n"]==1 else None))
        result=dict(workload=workload,variant=variant,profile=list(profile),direction=direction,version=v,pages=sum(expected),
                    cases=cases,before=before,after=after,delta=delta,cpu=cpu,host_wall_us=wall)
        if trace:result.update(trace_id=tid,trace=tracelog)
        return result

    def start(self):
        a,b=self.links
        pmk,lmk=secrets.token_hex(16),secrets.token_hex(16)
        epoch=int(time.time()*1e6);self.epoch=epoch
        a.hide=b.hide=[pmk,lmk,a.mac,b.mac]
        a.live_session=b.live_session=True
        self.pair(lambda i:self.links[i].send(f"RUN {i+1} {self.links[1-i].mac} {pmk} {lmk} {epoch+i}"))
        self.pair(lambda i:self.links[i].wait(rf"FULL ONLINE node={i+1}",timeout=50))
        x=CachedExchange(a,"ALLOC",1,1,timeout=45)
        # Allocate exactly four pages only once. A complete cached replay is legal
        # if rows were lost. Page IDs are allocator-selected, not assumed.
        x.read(["^FULL MFALLOC_DONE n=4$"])
        records=[metrics(row) for row in a.data[x.window_start:x.window_end] if row.startswith("FULL MFALLOC ")]
        if len(records)!=4:
            x.replay(["^FULL MFALLOC_DONE n=4$"])
            records=[metrics(row) for row in a.data[x.window_start:x.window_end] if row.startswith("FULL MFALLOC ")]
        assert len(records)==4,records
        for z in records:
            assert z["page"] not in self.refs and z["gen"]>0,z
            self.refs[z["page"]]=z["gen"]
        assert len(self.refs)==4,self.refs
        self.pages=sorted(self.refs)
        self.configure(OFF)
        stale=grouped(b,f"STALE {self.ref(self.pages[0])}",[r"^FULL MFSTALE .* deny=\d+$"],cache=(6,1))[0]
        assert stale["rc"]!=0 and stale["entered"]==stale["restores"]==0 and stale["deny"]==1,stale
        self.summary["stale"]=stale
        self.summary["guards"]=[self.batch(w,1,OFF,-1,guard=g) for w,g in (("dual",2),("shared",3),("dual",4))]
        self.checkpoint()
    def restore(self,prior):
        state=prior["resume_state"]
        assert prior["result"] in ("PASS","SMOKE_PASS"),"do not resume an incomplete/failed transaction"
        check=[hashlib.sha256(self.args.mac_a.encode()).hexdigest(),hashlib.sha256(self.args.mac_b.encode()).hexdigest()]
        assert state["identities"]==check,"resume endpoints do not match previous checked identities"
        self.epoch=int(state["epoch"]);self.seq=[int(x) for x in state["seq"]]
        self.version=int(state["version"]);self.sid=int(state["sid"])
        self.refs={int(p):int(g) for p,g in state["refs"].items()}
        self.pages=sorted(self.refs);assert len(self.pages)==4
        self.profile=tuple(state["profile"])
        def live(i):
            row=grouped(self.links[i],"SESSION",[rf"^FULL MFSESSION node={i+1} .* online=1$"],timeout=10)[0]
            assert row["epoch"]==self.epoch+i and row["seq"]==self.seq[i],row
            assert (row["multi"],row["policy"],row["fifo"],row["bundle"],row["early"],row["fast"],row["floor"])==self.profile,row
            assert row["allocated"]==(4 if i==0 else 0),row
            return row
        self.summary["resume_verified"]=self.pair(live)
        for l in self.links:l.live_session=True
        self.quiescent_stats();self.checkpoint()

    def run(self,ready,prior=None):
        if prior is None:self.start()
        else:self.restore(prior)
        for key in self.args.matrix:
            workload,p0,p1=MATRIX[key];profiles=(p0,p1)
            cohort={"workload":workload,"variants":[list(p0),list(p1)],"rows":[],"aggregate":{}}
            self.summary["cohorts"][key]=cohort
            counts=[0,0]
            for variant in abba_batches(self.args.batches,self.args.block):
                direction=counts[variant]%2
                row=self.batch(workload,direction,profiles[variant],variant)
                counts[variant]+=1;cohort["rows"].append(row)
                if sum(counts)%10==0:
                    print(f"{key} A={counts[0]} B={counts[1]}",flush=True);self.checkpoint()
            assert counts==[self.args.batches,self.args.batches],counts
            cohort["aggregate"]={str(v):aggregate([r for r in cohort["rows"] if r["variant"]==v],workload) for v in (0,1)}
            self.summary["completed_cohorts"].append(key)
            self.checkpoint()
            if self.args.stop_after and key==self.args.stop_after:break
        # Detailed rings are separate from >=100 trace-off performance cohorts.
        for key in self.args.trace:
            if key not in self.summary["completed_cohorts"]:continue
            workload,p0,p1=MATRIX[key]
            for variant,p in enumerate((p0,p1)):
                self.summary["traces"].append(self.batch(workload,1,p,variant,trace=True))
                self.checkpoint()
        self.summary["trace_diagnostics_ok"]=all(all(t["valid"] for t in r["trace"]) for r in self.summary["traces"]) if self.summary["traces"] else None

    def checkpoint(self):
        if self.epoch is not None and self.profile is not None:
            self.summary["resume_state"]=dict(epoch=self.epoch,seq=self.seq.copy(),version=self.version,sid=self.sid,
              refs=self.refs.copy(),profile=list(self.profile),
              identities=[hashlib.sha256(x.encode()).hexdigest() for x in (self.args.mac_a,self.args.mac_b)])
        (self.args.out/"summary.json").write_text(json.dumps(self.summary,indent=2)+"\n",encoding="utf-8")


def run(args):
    args.out.mkdir(parents=True,exist_ok=False)
    serial_helper.out=args.out;FastLink.pace=args.pace_ms/1000;FastLink.cached_readback_ms=args.readback_ms
    links=[FastLink(args.port_a,"A",args.mac_a),FastLink(args.port_b,"B",args.mac_b)]
    summary=dict(result="NOT_RUN",smoke=args.smoke,batches=args.batches,profiles=[],guards=[],cohorts={},completed_cohorts=[],traces=[],host_pacing=dict(pace_ms=args.pace_ms,readback_ms=args.readback_ms,case_readback_ms=max(1000,args.readback_ms),profile_readback_ms=max(2700,args.readback_ms)))
    try:
        with ThreadPoolExecutor(2) as pool:
            prior=None
            if args.resume_state:
                prior=json.loads(args.resume_state.read_text(encoding="utf-8"))
                assert prior["result"] in ("PASS","SMOKE_PASS")
                list(pool.map(lambda l:l.attach_live(),links))
                ready=prior["ready"];caps=prior["caps"]
            else:
                list(pool.map(lambda l:l.boot(),links))
                ready=[metrics(l.wait(r"FULL MFREADY .*",timeout=60).group(0)) for l in links]
                caps=[metrics(l.wait(r"PAIR CAP va=.*",timeout=30).group(0)) for l in links]
            assert all((r["config"],r["hardware"],r["multi"],r["manual"])==(16384,16384,1,1) for r in ready),ready
            assert ready[0]["va"]==ready[1]["va"] and ready[0]["va"]%1048576==0,ready
            assert all((d["bytes"],d["mmu"],d["pages"],d["contiguous"])==(1048576,16384,64,1) for d in caps),caps
            summary.update(result="MANUAL_IDLE",ready=ready,caps=caps)
            if not args.run:return
            runner=Runner(args,links,pool,summary)
            runner.run(ready,prior)
            runner.checkpoint()
            summary["result"]="SMOKE_PASS" if args.smoke else "PASS"
    except Exception as e:
        summary["result"]="FAIL";summary["error_type"]=type(e).__name__;summary["error"]=str(e)
        summary["last_observed"]={"A":last_observed(links[0]),"B":last_observed(links[1])}
        raise
    finally:
        for link in links:link.close()
        (args.out/"summary.json").write_text(json.dumps(summary,indent=2)+"\n",encoding="utf-8")


def args():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port-a",required=True);p.add_argument("--port-b",required=True)
    p.add_argument("--mac-a",required=True,type=serial_helper.mac_value);p.add_argument("--mac-b",required=True,type=serial_helper.mac_value)
    p.add_argument("--out",type=Path,required=True);p.add_argument("--run",action="store_true")
    p.add_argument("--smoke",action="store_true",help="short diagnostic, not reportable as >=100 performance cohort")
    p.add_argument("--batches",type=int,default=100);p.add_argument("--block",type=int,default=10)
    p.add_argument("--matrix",default="v3_single,v3_dual,v3_bidi,v3_mixed")
    p.add_argument("--resume-state",type=Path,help="resume a completed same live boot, verify epoch/role/seq; never reset or re-arm")
    p.add_argument("--stop-after",help="finish this complete cohort then exit normally; use --resume-state for fresh output with remaining groups")
    p.add_argument("--trace",default="",help="separate trace probes, comma-separated selected cohort names")
    p.add_argument("--pace-ms",type=int,default=8)
    p.add_argument("--readback-ms",type=int,default=2700,
                   help="opt-in shorter exact LAST probe after missing tagged SET/STAT; BCASE >=1000ms, PROFILE >=2700ms; hold fixed for each complete ABBA cohort")
    a=p.parse_args();a.matrix=a.matrix.split(",");a.trace=[s for s in a.trace.split(",") if s]
    assert a.port_a!=a.port_b and a.mac_a!=a.mac_b and (a.batches>=100 or a.smoke) and a.batches>0
    assert 1<=a.block<=a.batches and 5<=a.pace_ms<=250 and 100<=a.readback_ms<=2700
    assert not a.resume_state or a.run,"resume requires explicit --run"
    assert a.matrix and all(k in MATRIX for k in a.matrix+a.trace) and len(a.matrix)==len(set(a.matrix))
    assert not a.stop_after or a.stop_after in a.matrix
    return a


if __name__=="__main__":
    run(args())
