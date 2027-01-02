"""Offline runner/analysis smoke with a fake independent four-page model.
No hardware, no serial, no esptool, no RF/timing claims.
"""
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch
import contextlib, io, json, sys, threading, unittest
import analyze, run_dual

class Model:
    def __init__(self):
        self.owner=[None]*4
        self.version=[None]*4
        self.lock=threading.Lock()

    def board_type(self):
        model=self
        class Board:
            def __init__(self,port,expect,out):
                self.port=port
                self.mac=expect
                self.out=out
                self.mode=0
                self.counter=0
                self.ready=[]
                self.last=[]
                self.stat_attempt=0
            def reset(self):
                self.log=(self.out/(self.port+".log")).open("wb")
            def close(self):
                self.log.close()
            def send(self,text):
                cmd,*args=text.split()
                if cmd=="RUN":
                    self.node=int(args[0]);self.ready += ["ST RTREADY",f"ST STATE {self.node} 1"]
                elif cmd=="GEN":self.ready.append("ST GEN")
                elif cmd=="DEFINE":self.ready.append("ST DEFINE")
                elif cmd=="ALLOC":
                    i=int(args[0]);assert self.node==1
                    model.owner[i]=1
                    self.ready.append(f"ST ALLOC {i} {i} 1")
                elif cmd=="REF":self.ready.append(f"ST REF {args[0]}")
                elif cmd=="OPT":
                    self.mode=int(args[1]);self.ready.append(f"ST OPT {args[0]} {self.mode} 1")
                elif cmd in ("STAT","STATP"):
                    v=self.counter
                    counts={k:v for group in run_dual.STAT_PARTS for k in group}
                    counts.update({k:v for k in run_dual.STAT_MULTI|run_dual.STAT_MUX})
                    counts.update({k:0 for k in ("frozen","waiting","auth","drop","macfail")})
                    counts.update({k:100 for k in run_dual.GAUGES})
                    counts.update(mode=self.mode,node=self.node)
                    if cmd=="STAT":
                        self.ready.append("ST STAT "+args[0]+" "+" ".join(f"{k}={x}" for k,x in counts.items()))
                    else:
                        self.stat_attempt+=1
                        # First request fails (missing a whole part); the
                        # runner must issue a fresh STATP tag, never mutate.
                        parts=stat_lines(args[0],self.stat_attempt,counts)
                        order=(5,0,4,2,3,1) if self.stat_attempt>1 else (5,0,4,3,1)
                        # Include malformed torn line and identical duplicate,
                        # then valid parts in not-necessarily-ascending order.
                        self.ready.append(parts[2].rsplit(" end=",1)[0])
                        self.ready += [parts[i] for i in order]
                elif cmd=="FILL":
                    with model.lock:
                        assert model.owner==[1]*4,model.owner
                        model.version=[int(args[1])]*4
                    self.ready.append("ST FILL "+args[0])
                elif cmd=="BENCH":
                    op,w,v,m,o=map(int,args)
                    with model.lock:
                        for k in range(o,o+w):
                            assert model.owner[k]==3-self.node,(model.owner,self.node,k)
                            assert model.version[k]==v,(model.version,v,k)
                            model.owner[k]=self.node
                            model.version[k]+=1
                    self.counter+=w
                    self.last=[f"ST PAGE {op} idx={i} page={o+i} rc=0 attempts=1 busy=0 start_us=0 end_us={100*(i+1)} elapsed_us={100*(i+1)}" for i in range(w)]
                    self.last.append(f"ST BATCH {op} node={self.node} width={w} ver={v} acquired_us={w*100} verify_us=20 signal_us={10 if m else 0} lock_us={20 if m==2 else 0} unlock_us={30 if m==2 else 0} offset={o} errors=0")
                    self.ready.extend(self.last)
                elif cmd=="LAST":self.ready.extend(self.last)
                else:raise AssertionError(text)
            def until(self,prefix,timeout=20):
                b=prefix.decode()
                while self.ready:
                    line=self.ready.pop(0)
                    if line.startswith(b):return line
                raise TimeoutError(b)
        return Board

def stat_lines(tag,sample,counts):
    lines=[]
    for part,keys in enumerate(run_dual.STAT_PARTS):
        if part+1==len(run_dual.STAT_PARTS):keys=run_dual.STAT_MULTI|run_dual.STAT_MUX
        values=" ".join(f"{k}={counts[k]}" for k in sorted(keys))
        lines.append(f"ST STATP {tag} sample={sample} part={part} total={len(run_dual.STAT_PARTS)} {values} end={sample}")
    return lines

class PartBoard:
    def __init__(self,lines):self.lines=list(lines)
    def until(self,prefix,timeout=20):
        while self.lines:
            line=self.lines.pop(0)
            if line.startswith(prefix.decode()):return line
        raise TimeoutError("incomplete")

class RunnerTest(unittest.TestCase):
    def test_stat_parts_strict(self):
        required=frozenset().union(*run_dual.STAT_PARTS,run_dual.STAT_MULTI,run_dual.STAT_MUX)
        counts={k:0 for k in required}
        p=stat_lines(21,9,counts);q=stat_lines(21,10,{k:1 for k in counts})
        bad_tail=p[4].rsplit(" end=",1)[0]
        b=PartBoard([p[3],p[0],bad_tail,p[3],p[5],p[1],p[2],p[4]])
        self.assertEqual(run_dual.read_stat_parts(b,21,required),counts)
        with self.assertRaises(TimeoutError):
            run_dual.read_stat_parts(PartBoard([p[0],p[1],p[2],p[3],bad_tail,p[5]]),21,required)
        with self.assertRaises(ValueError):
            run_dual.read_stat_parts(PartBoard([p[0],p[1],q[2],q[3],q[4],q[5]]),21,required)
        conflicting=p[0].replace("node=0","node=1")
        with self.assertRaises(ValueError):
            run_dual.read_stat_parts(PartBoard([p[0],conflicting,*p[1:]]),21,required)
        # Wrong tag ignored, flags/parts checked, no contamination of a fresh sample.
        self.assertEqual(run_dual.read_stat_parts(PartBoard([*stat_lines(20,5,counts),*p]),21,required),counts)

    def test_ownership_roundtrip_and_duplex(self):
        model=Model()
        helper=SimpleNamespace(Board=model.board_type(),identity_ref=lambda p,folder:p)
        loader=SimpleNamespace(exec_module=lambda mod:None)
        spec=SimpleNamespace(loader=loader)
        with TemporaryDirectory() as t:
            path=Path(t)
            args=["run_dual.py",str(path),str(path/"out"),"--ports","A","B","--modes","4","7","7","4","--widths","1","2","4","--mix","0","2","--cycles","2","--gap-ms","0","--duplex","--last-replay","--stat-parts"]
            with patch.object(sys,"argv",args), patch.object(run_dual.importlib.util,"spec_from_file_location",return_value=spec), patch.object(run_dual.importlib.util,"module_from_spec",return_value=helper), contextlib.redirect_stdout(io.StringIO()):
                run_dual.main()
            rows=json.loads((path/"out/summary.json").read_text())
            self.assertEqual(len(rows),4*(3+1)*2)
            self.assertEqual(model.owner,[1]*4)
            for r in rows:
                self.assertEqual(r["verification_bytes"],4096*sum(x["batch"]["width"] for x in r["samples"]))
                self.assertEqual(r["missing_page_detail"],0)
                self.assertEqual(r["throughput_kib_s"],40000.)
                self.assertNotIn("imfree",r["deltas"][0])
            out=io.StringIO()
            with patch.object(sys,"argv",["analyze.py",str(path/"out/summary.json")]),contextlib.redirect_stdout(out):
                analyze.main()
            groups=json.loads(out.getvalue())
            self.assertEqual(len(groups),2*(3+1)*2)
            self.assertTrue(all(g["endpoint_throughput_kib_s"]==40000. for g in groups))
            self.assertTrue(all(g["heap_snapshots"]["imfree"]=={"min":100,"max":100} for g in groups))
if __name__=="__main__":unittest.main()
