"""Two owned, verified ESP32-C61 lab boards only; manual RAM pairing.
No key, device identifier or full flash data enters report. All timestamps local."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse,importlib.util,json,secrets,time,re,sys,statistics,math
if not __debug__:
 raise SystemExit("Do not disable validation assertions")
D=Path(__file__).resolve().parent
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument("identity_dir",type=Path,help="operator-confirmed private per-port Flash identity logs")
parser.add_argument("out",type=Path,help="new private evidence directory")
parser.add_argument("--ports",nargs=2,required=True,metavar=("HOME_PORT","CLIENT_PORT"))
args=parser.parse_args()
# The shared Windows USB-JTAG helper names local log files by port label.
if any(not re.fullmatch(r"COM[1-9][0-9]*",p,re.I) for p in args.ports):
 parser.error("enter two Windows COM device labels, not paths")
if args.ports[0].casefold()==args.ports[1].casefold():
 parser.error("home and client ports must differ")
spec=importlib.util.spec_from_file_location("short_runner",D.parent/"short_latency"/"run_dual.py")
helper=importlib.util.module_from_spec(spec)
spec.loader.exec_module(helper)
Board,identity_ref=helper.Board,helper.identity_ref
expected=[identity_ref(p,args.identity_dir) for p in args.ports]
if len({x.replace(":","").casefold() for x in expected})!=2:
 parser.error("expected device identities must differ")
out=args.out;out.mkdir(parents=True,exist_ok=False)
A,B=(Board(p,m,out) for p,m in zip(args.ports,expected))
# A=home / provider, B=client; no board is initialized by this runner.
pmk,lmk=secrets.token_hex(16),secrets.token_hex(16)
epoch=time.time_ns()//1_000_000
generation=epoch+10
results=[]
def cmd(b,msg,expect,timeout=12):
 b.send(msg);return b.until(expect.encode(),timeout)
def role(b,i,boot):
 other=B if b is A else A
 b.send(f'RUN {i} {other.mac} {pmk} {lmk} {boot} 0')
 b.until(b'ST RTREADY',40)
def gen(b):cmd(b,f'GEN {generation}','ST GEN')
def define(b):assert cmd(b,'DEFINE','ST DEFINE').endswith('1')
def ready(b):b.until(f'ST STATE {1 if b is A else 2} 1'.encode(),45)
seqtag=0
def start(b,obj,lane,seq,op,value=0,marker=0,timeout=2000,urgent=0):
 global seqtag
 seqtag+=1;tag=seqtag
 cmd(b,f'CALL {tag} {obj} {lane} {seq} {op} {value} {marker} {timeout} {urgent}',f'ST START {tag}')
 return tag
def finish(b,tag,want=None):
 ls=b.until(f'ST RETURN {tag} '.encode(),12).split();assert len(ls)==9,ls
 # ST RETURN tag rc status value marker elapsed_us time_us
 _,_,_,rc,state,val,marker,us,end=ls
 r=dict(tag=tag,role="home" if b is A else "client",rc=int(rc),status=state,value=int(val),marker=int(marker),elapsed_us=int(us),when_us=int(end))
 results.append(r);print('RESULT',tag,state,val,marker,us,flush=True)
 if want:assert state in (want,) if isinstance(want,str) else state in want, r
 if state not in ('UNKNOWN',):assert int(rc)==0,r
 return r
def call(b,obj,lane,seq,op,want,value=0,marker=0,timeout=2000,urgent=0):
 return finish(b,start(b,obj,lane,seq,op,value,marker,timeout,urgent),want)
S,W,L,T,U,Q,C=range(1,8)
def mem(b,op,pg=0,g=0,data=0):
 ls=cmd(b,f'MEM {op} {pg} {g} {data}','ST MEM',7).split()
 assert len(ls)==6,ls
 assert ls[2]=='0',ls
 return tuple(map(int,ls[3:]))
def peer_online(b,expected_epoch):
 until=time.monotonic()+35
 while time.monotonic()<until:
  st=cmd(b,'PEER','ST PEER').split()
  if st[-2]=='1' and int(st[-1])==expected_epoch:return
  time.sleep(.1)
 raise AssertionError('WCP peer/session did not establish')
def reset(b):
 b.close();b.reset()
def checkpoint(label):
 (out/'semantic.json').write_text(json.dumps(results,indent=2));print('PASS',label,flush=True)
def mode(b,tag,short):
 assert cmd(b,f'OPT {tag} {int(short)}',f'ST OPT {tag} ').endswith(str(int(short)))
def benchmark(obj,lane,startseq,tag,urgent,n=64,short=False):
 for b in (A,B):
  mode(b,tag,short);cmd(b,f'STAT {tag}',f'ST STAT {tag} ');cmd(b,'ARM','ST ARMED')
 B.send(f'BENCH {tag} {obj} {lane} {startseq} {n} {urgent}')
 end=B.until(f'ST BENCH {tag} '.encode(),45);assert end.split()[-1]==str(n)
 for b in (A,B):
  cmd(b,f'STAT {tag}',f'ST STAT {tag} ');cmd(b,'DUMP','ST TRACE',20)
 print('PASS bench',obj,tag,urgent,n,flush=True)
def main():
 try:
  with ThreadPoolExecutor(2) as ex:list(ex.map(lambda b:b.reset(),(A,B)))
  # independent boots; no auto definition
  with ThreadPoolExecutor(2) as ex:list(ex.map(lambda x:role(*x),((A,1,epoch),(B,2,epoch+1))))
  for b in (A,B):ready(b);gen(b)
  define(A)
  # Explicit compatibility fallback when only requester supports short confirm.
  mode(A,901,False);mode(B,901,True)
  call(B,4,3,1,S,'SIGNALLED')
  for b in (A,B):mode(b,902,True)
  # event B waits first, A signals (local home), same signal replay returns same seq.
  h=start(B,2,0,1,W,0);time.sleep(.035)
  a=call(A,2,0,1,S,'SIGNALLED');r=finish(B,h,'READY');assert a['value']==r['value']==1
  assert call(A,2,0,1,S,'SIGNALLED')['value']==1
  assert call(B,2,0,2,W,'READY',0)['value']==1
  h=start(A,2,1,1,W,1);time.sleep(.025)
  assert call(B,2,1,1,S,'SIGNALLED')['value']==2
  assert finish(A,h,'READY')['value']==2;checkpoint('local/remote wait-before/after, duplicate signal, push')
  # Mutex held by remote B. Home A may not grant another. Cross-node real WDSM write/read.
  lock=call(B,1,0,1,L,'GRANTED')
  assert call(A,1,0,1,T,'BUSY')['value']==0
  pg,g,_=mem(A,1)
  mem(B,2,pg,g);mem(B,3,pg,g,305419896)
  h=start(A,1,0,2,L);time.sleep(.025)
  released=call(B,1,0,2,U,'RELEASED',lock['value'],1);assert released['marker']==1
  granted=finish(A,h,'GRANTED');assert granted['marker']==1 and granted['value']>lock['value']
  assert mem(A,4,pg,g)[2]==305419896
  mem(A,2,pg,g);mem(A,3,pg,g,2882400001)
  call(A,1,0,3,U,'RELEASED',granted['value'],2)
  again=call(B,1,0,3,L,'GRANTED');assert again['marker']==2 and mem(B,4,pg,g)[2]==2882400001
  call(B,1,0,4,U,'RELEASED',again['value'],2)
  checkpoint('real queued mutex handoff and WDSM published values in both directions')
  # Actual reliable signal and uncontended lock/unlock performance; same config.
  for i,p in enumerate((0,1,1,0)):
   benchmark(4,0,1+64*i,100+i,1,short=bool(p))
   benchmark(3,0,1+128*i,200+i,1,short=bool(p))
  for b in (A,B):mode(b,903,True)
  # Lost application result after real commit (test injection), timeout unknown.
  cmd(A,'DROP','ST DROP')
  unknown=call(B,3,1,1,L,'UNKNOWN',timeout=70);assert unknown['rc'] in (4,0)
  assert call(A,3,1,1,T,'BUSY')['status']=='BUSY'
  grant=call(B,3,1,1,Q,'GRANTED')
  same=call(B,3,1,1,L,'GRANTED');assert grant['value']==same['value']
  # A pending waiter times out, then CANCEL resolves same operation.
  assert call(A,3,1,2,L,'UNKNOWN',timeout=80)['status']=='UNKNOWN'
  call(A,3,1,2,C,'CANCELLED')
  call(B,3,1,2,U,'RELEASED',grant['value'])
  later=call(A,3,1,3,T,'GRANTED');call(A,3,1,4,U,'RELEASED',later['value'])
  checkpoint('injected loss, unknown timeout, query replay, cancel queued, no double hold')
  # Reset physical holder B while a grant exists. A does not restore or regrant.
  held=call(B,3,2,1,L,'GRANTED')
  reset(B)
  call(A,3,2,1,T,'BUSY') # home remains alive, holder radio absent; no stealing
  role(B,2,epoch+100);gen(B);peer_online(B,epoch);peer_online(A,epoch+100)
  call(B,3,2,1,Q,'OWNERDEAD')
  call(A,3,2,2,T,'BUSY')
  checkpoint('physical holder reset and rejoin; old grant not reissued')
  # Reset physical home. No DEFINE; old generation has no authority.
  reset(A);role(A,1,epoch+200);gen(A);peer_online(A,epoch+100);peer_online(B,epoch+200)
  call(A,3,3,1,T,('STALE','OWNERDEAD'))
  call(B,3,3,1,T,('STALE','OWNERDEAD'))
  checkpoint('physical home restart; prior generation not recreated')
  print('COMPLETE',len(results),flush=True)
 finally:
  for b in (A,B):b.close()
if __name__=='__main__':main()
