"""Offline ownership model, no serial/RF or timing performance claims."""
import unittest, tempfile, threading
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from run_three import plan_for, TWO_NODE, WORKLOADS, collect_case, Runner, aggregate, stat_parts, STAT_PARTS, validate_owner_masks, mode_value, trace_records, trace_local_stages

class Fake:
 def __init__(self,rows,replay=None):
  self.rows=list(rows);self.replay=replay;self.commands=[]
 def until(self,prefix,tmo=1):
  while self.rows:
   x=self.rows.pop(0)
   if x.startswith(prefix.decode()):return x
  raise TimeoutError(prefix)
 def send(self,cmd):
  self.commands.append(cmd)
  if cmd.startswith("LAST"):self.rows.extend(self.replay or [])
def page(tag,i,p):
 return f"ST PAGE {tag} idx={i} page={p} rc=0 attempts=1 busy=0 start_us=0 end_us=20 elapsed_us=20"
def batch(tag):
 return f"ST BATCH {tag} node=1 width=2 ver=6 acquired_us=20 verify_us=3 begin_us=100 signal_us=0 lock_us=0 unlock_us=0 offset=0 errors=0"
class Tests(unittest.TestCase):
 def test_modes_and_trace_integrity(self):
  for n in (80,1104,2128,4176,8191):self.assertEqual(mode_value(str(n)),n)
  for n in (-1,512,8192):
   with self.assertRaises(Exception):mode_value(str(n))
  lines=["R 100 1 40 1 0","F 130 12 40 2 0 21 1 1","ST FLOW_END events=1 overflow=0","ST END events=1 overflow=0"]
  self.assertTrue(trace_records(lines)["valid"])
  self.assertFalse(trace_records(lines[1:])["valid"])
  self.assertFalse(trace_records(lines+["R 101 1 40 truncated"])["valid"])
 def test_local_trace_page_transaction_join(self):
  # Local MCU wraps uint32 between request and publish. Same page/txn only.
  start=0xfffffff0;tag=3;pg=9;txn=99
  ts=lambda x:(start+x)&0xffffffff
  row={"flows":[{"node":0,"tag":tag,"batch":{"begin_us":start,"acquired_us":100},"pages":[{"page":pg}]}]}
  short=[[ts(1),1,45,tag,pg],[ts(10),2,45,txn,1],[ts(12),3,45,txn,8],
         [ts(30),5,46,txn,10],[ts(31),6,46,txn,10],[ts(40),10,46,txn,1],[ts(50),15,46,tag,pg]]
  flow=[[ts(11),15,45,2,0,txn,pg,7],[ts(49),16,46,2,0,txn,pg,7]]
  trace={"valid":True,"short":short,"flow":flow}
  q=trace_local_stages(row,[trace])[0]
  self.assertEqual(q["app_queue_us"],9);self.assertEqual(q["queue_submit_us"],2)
  self.assertEqual(q["submit_first_rx_us"],18);self.assertEqual(q["first_rx_publish_us"],19)
  self.assertEqual(q["publish_callback_us"],1);self.assertEqual(q["route_sources"],[2])
  self.assertEqual(trace_local_stages(row,[dict(trace,valid=False)]),[])
 def test_warm_rows_separate(self):
  from types import SimpleNamespace
  from unittest.mock import patch
  class Rec:
   run=Runner.run
   def __init__(self):self.summary={"cohorts":{},"completed":[]};self.n=3
   def start(self):self.owner={0:0}
   def verify_owners(self,*a):pass
   def checkpoint(self):pass
   def batch(self,name,role,mode,variant):
    old=self.owner[0];self.owner[0]=(role+1)%3
    return {"variant":variant,"role":role,"natural":old==role}
  h=Rec()
  args=SimpleNamespace(matrix=["single"],modes=[80,1104],batches=4,block=1,warm_batches=2,stop_after=None,trace=[])
  with patch("run_three.aggregate",lambda rows:{"n":len(rows)}):h.run(args)
  c=h.summary["cohorts"]["single"]
  self.assertEqual(len(c["rows"]),8);self.assertEqual(len(c["warm_rows"]),10)
  self.assertTrue(all(r["natural"] for r in c["warm_rows"]))
  for v in (0,1):
   self.assertEqual([r["role"] for r in c["rows"] if r["variant"]==v],[0,1,2,0])
   self.assertEqual(c["aggregate"][v]["n"],4)
 def test_all_roles(self):
  widths=dict(single=1,idle=2,fanout=4,fanin=2,triangle1=3,triangle=6,mixed=6,fixed=1,fixed2=2,fixed_mixed=2,bidi=4,bidi_mixed=4)
  for name in WORKLOADS:
   for r in range(3):
    p=plan_for(name,r,3);indices=[]
    for dst,o,w,src,m,sync in p:
     self.assertEqual(w,len(src));self.assertNotIn(dst,src);self.assertNotEqual(dst,sync);indices+=list(range(o,o+w))
    self.assertEqual(len(indices),len(set(indices)));self.assertEqual(len(indices),widths[name])
 def test_two_three_same_pair(self):
  for name in TWO_NODE:
   for role in range(2):
    self.assertEqual(plan_for(name,role,2),plan_for(name,role,3))
  validate_owner_masks({0:0,1:1},[1,2])
  with self.assertRaises(AssertionError):plan_for("triangle",0,2)
 def test_replay_does_not_mix_original_and_cached(self):
  b=Fake([page(4,0,8)],["ST LAST_BEGIN 4 3",page(4,0,8),page(4,1,2),batch(4),"ST LAST_END 4 3"])
  r=collect_case(b,4,2,0,6,0,[8,2]);self.assertTrue(r["replayed"]);self.assertEqual(b.commands,["LAST 4"])
 def test_wrong_physical_page_fails(self):
  b=Fake([page(4,0,8),page(4,1,2),batch(4)])
  with self.assertRaises(AssertionError):collect_case(b,4,2,0,6,0,[1,2])
  self.assertFalse(b.commands)
 def test_partial_snapshot_rejected(self):
  x=["ST STATP 5 sample=10 part=%d total=%d "%(i,len(STAT_PARTS))+" ".join(f"{k}=1" for k in keys)+" end=10" for i,keys in enumerate(STAT_PARTS)]
  d=stat_parts(Fake(x),5,1);self.assertEqual(d["tx"],1)
  with self.assertRaises((TimeoutError,AssertionError)):stat_parts(Fake(x[:-1]),5,1)
 def test_stat_nudge_releases_original_sample(self):
  rows=[f"ST STATP 5 sample=10 part={i} total={len(STAT_PARTS)} "+" ".join(f"{k}=1" for k in keys)+" end=10" for i,keys in enumerate(STAT_PARTS)]
  class Delayed(Fake):
   def send(self,cmd):
    self.commands.append(cmd)
    if cmd=="SESSION":
     self.rows += ["ST SESSION node=1 epoch=99 mode=0 live=1",rows[-1].replace("STATP 5","STATP 4"),rows[-1]]
  b=Delayed(rows[:-1])
  d=stat_parts(b,5,1)
  self.assertEqual(d["tx"],1);self.assertEqual(d["host_stat_nudged"],1);self.assertEqual(b.commands,["SESSION"])
 def test_stat_nudge_wrong_sample_fails(self):
  rows=[f"ST STATP 5 sample=10 part={i} total={len(STAT_PARTS)} "+" ".join(f"{k}=1" for k in keys)+" end=10" for i,keys in enumerate(STAT_PARTS)]
  class Delayed(Fake):
   def send(self,cmd):
    self.commands.append(cmd);self.rows.append(rows[-1].replace("sample=10","sample=11").replace("end=10","end=11"))
  b=Delayed(rows[:-1])
  with self.assertRaises(AssertionError):stat_parts(b,5,1)
  self.assertEqual(b.commands,["SESSION"])
 def test_stat_nudge_only_once(self):
  b=Fake([])
  with self.assertRaises(TimeoutError):stat_parts(b,5,1)
  self.assertEqual(b.commands,["SESSION"])
 def test_replay_envelope_reject(self):
  b=Fake([],["ST LAST_BEGIN 4 3",page(4,0,8),page(4,1,2),batch(4),"ST LAST_END 4 2"])
  with self.assertRaises(AssertionError):collect_case(b,4,2,0,6,0,[8,2])
 def test_owners_masks(self):
  ledger={0:0,1:1,2:2,3:0,4:1,5:2}
  validate_owner_masks(ledger,[9,18,36])
  for invalid in ([9,18,37],[9,18,32],[18,9,36],[9,18,100]):
   with self.assertRaises(AssertionError):validate_owner_masks(ledger,invalid)
 def test_model_batches(self):
  class Model(Runner):
   def configure(self,m):self.mode=m
   def settle(self):
    return [dict(mode=self.mode,published=x,auth=0,tx=x*4) for x in self.pubs]
   def fill(self,i,index,v):
    assert self.model[index]==i
    self.ver[index]=v;self.version[index]=v
   def take(self,job,v):
    i,o,w,src,m,sync,t=job
    with self.lock:
     for k,s in zip(range(o,o+w),src):
      assert self.model[k]==s and self.ver[k]==v
      self.model[k]=i;self.ver[k]=v+1;self.pubs[i]+=1
    return dict(node=i,pages=[dict(elapsed_us=20) for _ in src],sources=src,mix=m,batch=dict(acquired_us=20,signal_us=10,lock_us=10,unlock_us=10))
  with tempfile.TemporaryDirectory() as td,ThreadPoolExecutor(3) as ex:
   for n in (2,3):
    r=Model([None]*n,ex,Path(td),.25,{})
    r.model={i:i//2%n for i in range(6)};r.owner=r.model.copy();r.ver={i:100 for i in range(6)};r.version=r.ver.copy();r.pubs=[0]*n;r.lock=threading.Lock()
    for name in (WORKLOADS if n==3 else TWO_NODE):
     allrows=[]
     for role in range(n):
      z=r.batch(name,role,8,0);allrows.append(z)
      self.assertEqual(r.owner,r.model);self.assertEqual(r.version,r.ver)
      self.assertEqual(len(z["delta"]),n)
     self.assertEqual(aggregate(allrows)["n"],n)
if __name__=="__main__":unittest.main()
