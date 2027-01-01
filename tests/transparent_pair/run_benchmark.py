"""Manual, non-flashing dual-C61 benchmark coordinator.
Use only experimentally provisioned boards following docs/kernel-wcode-bench.md.
There is no flash programmer, partition initialization or automatic write retry.
The owner must independently verify identity, backup, guard and authorized blank
cache slots before explicitly arming a code cohort. Output is local and redacted.
"""

if not __debug__:
    raise SystemExit("Hardware fixture requires assertions: do not use python -O or PYTHONOPTIMIZE.")
from pathlib import Path
from datetime import datetime
from concurrent.futures import ThreadPoolExecutor
import threading,time,re,serial,secrets,sys,json,struct,argparse,statistics,math
from serial.tools.list_ports import comports
from esptool.targets.esp32c61 import ESP32C61ROM
out=None

def mac_value(text):
    result=text.replace(':','').replace('-','').lower()
    if not re.fullmatch(r'[0-9a-f]{12}', result):
        raise argparse.ArgumentTypeError('expected a six-byte MAC (hex)')
    return result

class Link:
 def __init__(self,p,label,expected_mac):
  self.p=p;self.label=label;self.expected_mac=expected_mac;self.mac=None
  self.h=None;self.buf=b'';self.stop=False;self.thread=None;self.hide=[expected_mac]
  self.data=[];self.cv=threading.Condition();self.event_lock=threading.Lock()
  self.events=(out/f'{label}-commands.jsonl').open('w',encoding='utf-8')
  self.log=(out/f'{label}-serial.log').open('w',encoding='utf-8',newline='\n')
 def event(self,kind,**fields):
  with self.event_lock:
   self.events.write(json.dumps(dict(kind=kind,monotonic_s=time.monotonic(),**fields))+chr(10));self.events.flush()
 def mk(self):
  h=serial.Serial(None,115200,timeout=.065,write_timeout=2);h.dtr=h.rts=False;h.port=self.p;h.open();return h
 def boot(self):
  assert any(x.device==self.p and (x.vid,x.pid)==(0x303a,0x1001) for x in comports())
  self.h=self.mk();esp=ESP32C61ROM(self.h,115200);esp.connect('default-reset')
  self.mac=bytes(esp.read_mac()).hex()
  if self.mac!=self.expected_mac:raise RuntimeError(f'{self.label}: chip identity mismatch; refusing to arm')
  self.h.dtr=self.h.rts=False;self.h.reset_input_buffer()
  try:esp.watchdog_reset()
  except (OSError,serial.SerialException):pass
  self.thread=threading.Thread(target=self.reader,daemon=True);self.thread.start()
 def handle(self,raw):
  line=raw.decode('utf8','replace').strip()
  if not line:return
  for key in self.hide:
   line=re.sub(re.escape(key),'[redacted]',line,flags=re.IGNORECASE)
  line=re.sub(r'\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b','[device redacted]',line)
  if line.startswith('RUN '):line='[private session configuration redacted]'
  with self.cv:
   self.data.append(line);self.log.write(line+'\n');self.log.flush();self.cv.notify_all()
  if any(k in line for k in ('PAIR ','KDATA ','KCODE ','KNET ','KOWNER ')) or any(x in line.lower() for x in ('panic','assert failed','abort()','guru meditation','backtrace:','assertion','core  0')):print(self.p,line,flush=True)
 def reader(self):
  while not self.stop:
   try:b=self.h.read(max(1,self.h.in_waiting))
   except (ValueError,OSError,serial.SerialException) as e:
    self.event('usb_read_error',exception=type(e).__name__)
    try:self.h.close()
    except Exception:pass
    time.sleep(.10)
    if self.stop:break
    try:self.h=self.mk();self.event('usb_reopened')
    except (OSError,serial.SerialException):pass
    continue
   if b:
    self.buf+=b
    while b'\n' in self.buf:
     x,self.buf=self.buf.split(b'\n',1);self.handle(x)
 def wait(self,pattern,after=0,timeout=48):
  e=time.monotonic()+timeout;rx=re.compile(pattern)
  with self.cv:
   while True:
    for line in self.data[after:]:
     if m:=rx.search(line):return m
     if any(x in line for x in ('PAIR FAIL','KCODE FAIL','KDATA FAIL','KDATA BUSY','KDATA INVALID','KDATA POST','KDATA CANCELLED')) or 'Guru Meditation' in line or 'assert failed' in line or 'abort()' in line:raise RuntimeError(self.p+': '+line)
    if time.monotonic()>e:raise TimeoutError(f'{self.p} timeout waiting {pattern}')
    self.cv.wait(min(1,max(.01,e-time.monotonic())))
 def send(self,x):
  # Allow VFS stdout flushing and prior callback busy=false to settle.
  # A write command is sent exactly once. A timeout is never automatically retried.
  time.sleep(.04)
  with self.cv:n=len(self.data)
  payload=(x+'\n').encode()
  safe='RUN [private session configuration redacted]' if x.startswith('RUN ') else x
  self.event('send_begin',command=safe,expected_bytes=len(payload),after_line=n)
  written=self.h.write(payload);self.h.flush()
  self.event('send_done',command=safe,written=written)
  assert written==len(payload),f'{self.p}: incomplete serial write {written}/{len(payload)}'
  return n
 def close(self):
  self.stop=True
  if self.thread:self.thread.join(1)
  if self.h:
   try:self.h.close()
   except Exception:pass
  self.log.close();self.events.close()
def wait_outcome(l,pattern,after,timeout,flush_after):
 # ESP USB/JTAG output sometimes remains buffered until more input arrives.
 # A read-only STAT can release that output. Never resend the original command.
 deadline=time.monotonic()+timeout
 first=min(flush_after,timeout)
 try:return l.wait(pattern,after=after,timeout=first)
 except TimeoutError:
  remaining=deadline-time.monotonic()
  if remaining<=0:raise
  l.flush_probe_pending=True
  l.event('readonly_flush_probe',expected_pattern=pattern,after_line=after,remaining_s=remaining)
  probe=l.send('STAT')
  m=l.wait(pattern,after=after,timeout=max(.01,deadline-time.monotonic()))
  # Do not let the probe's stats be mistaken for a later benchmark STAT.
  l.wait(r'KNET .*',after=probe,timeout=max(.01,deadline-time.monotonic()))
  l.event('readonly_flush_resolved',expected_pattern=pattern,probe_after_line=probe)
  l.flush_probe_pending=False
  return m
def result(l,x,p,timeout=35):
 n=l.send(x);m=wait_outcome(l,p,n,timeout,2.7);return m.group(0)
def metrics(line):
 return {k:int(v,16 if k in ('pc','hash','va') else 10) for k,v in re.findall(r'([a-z_0-9]+)=(-?[0-9a-f]+)(?=\s|$)',line)}
def main(port_a,port_b,mac_a,mac_b,idle=False,mode=0,ordinary=False,code=(),pairs=0,ordinary_samples=1):
 assert idle or mode in (1,4,5),mode
 a,b=Link(port_a,'A',mac_a),Link(port_b,'B',mac_b);summary=dict(result='NOT_RUN',only_manual_command=True,mode=mode,ordinary=ordinary,code=[list(x) for x in code])
 try:
  with ThreadPoolExecutor(2) as ex:list(ex.map(lambda x:x.boot(),[a,b]))
  av=int(a.wait(r'PAIR READY va=([0-9a-f]+) mmu=16384 manual=1').group(1),16);bv=int(b.wait(r'PAIR READY va=([0-9a-f]+) mmu=16384 manual=1').group(1),16)
  assert av==bv and av%16384==0,(hex(av),hex(bv))
  if idle:
   time.sleep(2);assert not any('PAIR BOUND' in z for l in (a,b) for z in l.data)
   summary['result']='MANUAL_IDLE';return
  pmk,lmk=secrets.token_hex(16),secrets.token_hex(16);epoch=int(time.time()*1000000)
  for l in (a,b):l.hide=[pmk,lmk,a.mac,b.mac]
  a.send(f'RUN 1 {b.mac} {pmk} {lmk} {epoch} {mode}');b.send(f'RUN 2 {a.mac} {pmk} {lmk} {epoch+1} {mode}')
  a.wait(r'PAIR ONLINE node=1',timeout=60);b.wait(r'PAIR ONLINE node=2',timeout=60)
  alloc=metrics(result(a,'ALLOC',r'PAIR ALLOC .*'));assert alloc['status']==0 and alloc['page']==0 and alloc['va']==av and alloc['gen']>0,alloc
  g=alloc['gen'];steps=[];stats=[];intermediate=[]
  def st(l):
   n=l.send('STAT')
   r=metrics(l.wait(r'PAIR STAT .*',after=n,timeout=35).group(0))
   if mode>=4:
    x=metrics(l.wait(r'PAIR SINGLE .*',after=n,timeout=35).group(0));assert r['node']==x['node'];r.update(x)
   wire=metrics(l.wait(r'KNET .*',after=n,timeout=35).group(0));owner=metrics(l.wait(r'KOWNER .*',after=n,timeout=35).group(0));assert wire['node']==owner['node']==r['node'];r['wire']=wire;r['owner']=owner
   return r
  for l,op,other in [(a,1,b),(b,2,a),(a,3,b)]:
   v=metrics(result(l,f'DO {op} {g}',r'PAIR STEP .*'));steps.append(v);assert v['op']==op and v['status']==0 and v['errors']==0 and v['n']==1024 and v['sum']==(523776 if op==1 else 1047552) and v['restores']==(0 if mode==3 and op==1 else 1) and v['loads']+v['stores']==v['restores'] and v['pc']!=0,v
   samples=[]
   for _ in range(8):
    me,peer=st(l),st(other)
    samples.append([me,peer])
    assert me['writable']==1 and peer['writable']==0,(me,peer)
    if me['writable']==1 and peer['writable']==0 and peer['frozen']==0:break
    time.sleep(.2)
   assert me['writable']==1 and peer['writable']==0 and peer['frozen']==0,(me,peer)
   stats.append([me,peer]);intermediate.append(samples)
  assert steps[1]['hash']==steps[2]['hash']
  finA,finB=stats[-1]
  assert finA['data_tx']>=1 and finB['data_tx']>=1 and finA['published']>=1 and finB['published']>=1 and finA['revokes']>=1 and finB['revokes']>=1,(finA,finB)
  inject={}
  if mode>=4:
   for l,r in ((a,finA),(b,finB)):
    assert r['staged_from_rx']==1 and r['published']==1 and r['taken']==1 and r['snapshot_to_tx']>=r['data_tx'],r
    log='\n'.join(l.data)
    if mode==5:
     assert r['snapshot_to_tx']>=r['data_tx']+1,r
     assert log.count('PAIR INJECT reserved_busy deny=1 frozen=1')==1
     crc=re.findall(r'PAIR INJECT submit_rejected deny=1 frozen=1 crc=([0-9a-f]{8})',log)
     retry=re.findall(r'PAIR INJECT retry_crc=([0-9a-f]{8}) equal=1 deny=1 frozen=1',log)
     assert len(crc)==1 and retry and all(x==crc[0] for x in retry),(crc,retry)
     assert log.count('PAIR INJECT ack_delay_ms=100')==1
     inject[l.p]={'source_frozen_denied_on_injected_busy_submit_and_retry':True,'first_submit_crc':crc[0],'retry_crc':retry,'ack_schedule_delay_ms':100,'observed_mid_frozen':any(pair[1]['node']==r['node'] and pair[1]['frozen']>0 for q in intermediate for pair in q)}
    elif mode==4:assert 'PAIR INJECT' not in log

  ordrows=[];code_rows=[];post=[];repeated=[];apply_latency=[]
  def transfer(l,op,other):
   v=metrics(result(l,f'DO {op} {g}',r'PAIR STEP .*'))
   assert v['status']==0 and v['op']==op and v['n']==1024 and v['errors']==0,v
   if op==6:assert v['sum']==523776 and v['hash']==steps[0]['hash'] and v['restores']==0,v
   else:assert v['sum']==1047552 and v['hash']==steps[2]['hash'] and v['restores']==1 and v['pc']!=0,v
   for _ in range(8):
    me,peer=st(l),st(other)
    assert me['writable']==1 and peer['writable']==0
    if peer['frozen']==0:break
    time.sleep(.2)
   assert peer['frozen']==0
   return dict(step=v,stats=[me,peer])
  for i in range(pairs):
   repeated.extend((transfer(b,4,a),transfer(a,5,b)))
  def distribution(xs):
   xs=sorted(xs)
   return dict(n=len(xs),mean=statistics.mean(xs),p50=xs[math.ceil(.50*len(xs))-1],p95=xs[math.ceil(.95*len(xs))-1],minimum=xs[0],maximum=xs[-1]) if xs else None
  data_latency={side:distribution([q['step']['us'] for q in repeated if q['step']['node']==who]) for side,who in (('AtoB',2),('BtoA',1))}
  data_latency['combined']=distribution([q['step']['us'] for q in repeated])

  def cmd(l,op,text,timeout=35):
   bef=[st(a),st(b)] if op in ('FETCH','APPLY') else []
   before=len(l.data);v=metrics(result(l,text,rf'KDATA {op} .*',timeout))
   assert v.get('node')==(1 if l is a else 2),(op,v)
   net={}
   if bef:
    after=[st(a),st(b)]
    for old,new in zip(bef,after):
     ds={k:new['wire'][k]-old['wire'][k] for k in new['wire'] if k!='node'}
     assert all(vv>=0 for vv in ds.values()) and ds['auth_fail']==0,ds
     net[new['node']]=ds
    if v['status']==0 and (op=='FETCH' or v.get('code')==0):
     assert all(d['tx_frames']>0 and d['rx_frames']>0 for d in net.values()),(op,net)
   ordrows.append(dict(op=op,fields=v,net_includes_control=net))
   return v
  def pattern(n,add=0):
   values=[(0x12345678+i*0x9e3779b9+(add if i==0 else 0))&0xffffffff for i in range(n//4)]
   raw=struct.pack('<'+'I'*len(values),*values)
   h=2166136261
   for c in raw:h=((h^c)*16777619)&0xffffffff
   return values[0],h
  def checkdata(v,n,add=0):
   val,h=pattern(n,add)
   assert v['status']==0 and v['value']==val and v['bytes']==n and v['hash']==h,v
  if ordinary or code:
   o=cmd(b,'ALLOC','ORDALLOC')
   assert o['status']==0 and o['page']>0 and o['gen']>0 and o['va']==av+4096*o['page'],o
   rr=f"{o['va']:08x} {o['gen']}";bad=f"{o['va']:08x} {o['gen']+1}"
   checkdata(cmd(b,'INIT',f'ORDINIT {rr}'),4096)
   for _ in range(ordinary_samples):
    for n in (4,4096):checkdata(cmd(a,'FETCH',f'ORDFETCH {rr} {n}'),n)
   for q in (0,0,1):
    r=cmd(a,'APPLY',f'ORDAPPLY {rr} 1 7 {q}')
    assert r['status']==0 and r['code']==0 and r['value']==pattern(4,7)[0],r
   add_total=7
   apply_latency=[next(x['fields']['us'] for x in ordrows if x['op']=='APPLY')]
   for req in range(2,ordinary_samples+1):
    v=cmd(a,'APPLY',f'ORDAPPLY {rr} {req} 7 0')
    add_total+=7
    assert v['status']==0 and v['code']==0 and v['value']==pattern(4,add_total)[0],v
    apply_latency.append(v['us'])
   v=cmd(b,'VERIFY',f'ORDVERIFY {rr} {add_total}');checkdata(v,4096,add_total);assert v['errors']==0
   lock=cmd(b,'LOCK',f'ORDLOCK {rr} 1');assert lock['status']==0 and lock['locked']==1
   fail=cmd(a,'FETCH',f'ORDFETCH {rr} 4')
   assert fail['status']!=0,fail
   lock=cmd(b,'LOCK',f'ORDLOCK {rr} 0');assert lock['status']==0 and lock['locked']==0
   checkdata(cmd(a,'FETCH',f'ORDFETCH {rr} 4'),4,add_total)
   fail=cmd(a,'FETCH',f'ORDFETCH {bad} 4');assert fail['status']!=0,fail
   fail=cmd(a,'APPLY',f'ORDAPPLY {bad} {ordinary_samples+1} 19 0');assert fail['status']!=0 or fail['code']!=0,fail
   fail=cmd(a,'FETCH',f'ORDFETCH {av:08x} {g} 4');assert fail['status']==11,fail
   v=cmd(b,'VERIFY',f'ORDVERIFY {rr} {add_total}');checkdata(v,4096,add_total);assert v['errors']==0
  for cm,ss in code:
   ba,bb=st(a),st(b)
   provider_before=metrics(result(a,'CODESTAT',r'KCODE PROVIDER .*'))
   if ss==1:
    prep=transfer(a,6,b)
    start=b.send(f'NESTCOLD {cm} {ss} {g}')
   else:prep=None;start=b.send(f'CODE {cm} {ss}')
   wait_outcome(b,rf'KCODE PASS mode={cm} sample={ss} value=43',start,120,10)
   logs=b.data[start:]
   phases={}
   for tag in ('START','NEST_COLD' if ss==1 else 'COLD','HOT1000','SCAN','REOPEN'):
    ls=[x for x in logs if re.search(rf'KCODE {tag} mode={cm} sample={ss}(?: |$)',x)]
    assert len(ls)==1,(tag,ls)
    phases[tag]=metrics(ls[0])
    assert phases[tag]['status']==0,(tag,phases[tag])
   c,h,reop=phases['NEST_COLD' if ss==1 else 'COLD'],phases['HOT1000'],phases['REOPEN']
   assert c['value']==(1047552 if ss==1 else 43) and h['value']==reop['value']==43
   assert c['faults']==2 and c['downloads']==2 and c['pull_bytes']==32504 and c['pull_calls']==8 and c['pull_errors']==0,c
   assert c['program_calls']==8 and c['program_bytes']==(32768 if cm else 42872) and c['erase_calls']==(0 if cm else 4) and c['erase_sectors']==(0 if cm else 12),c
   assert h['faults']==c['faults'] and h['downloads']==c['downloads'] and h['pull_bytes']==c['pull_bytes'] and h['program_calls']==c['program_calls'],h
   assert reop['faults']==2 and reop['downloads']==0 and reop['flash_hits']==2 and reop['pull_bytes']==0 and reop['pull_calls']==c['pull_calls'] and reop['program_calls']==0 and reop['erase_calls']==0,reop
   scan=phases['SCAN'];assert scan['recovered']==2 and scan['quarantined']==0 and scan['downloads']==0 and scan['pull_bytes']==0 and scan['program_calls']==0 and scan['erase_calls']==0,scan
   pcs=[x.lower() for x in logs if 'code_fault' in x and 'mepc=' in x]
   assert len(pcs)==4 and [re.search(r'mepc=([0-9a-f]+)',x).group(1) for x in pcs]==(['42780020','42784008','42780000','42784000'] if ss==1 else ['42780000','42784000','42780000','42784000']),pcs
   aa,ab=st(a),st(b)
   provider_after=metrics(result(a,'CODESTAT',r'KCODE PROVIDER .*'))
   bins=[f'p{i}c{j}' for i in (1,2) for j in range(4)]
   provider_delta={k:provider_after[k]-provider_before[k] for k in ('served_requests','served_bytes','bad',*bins)}
   assert provider_delta['served_requests']>=8 and provider_delta['served_bytes']>=c['pull_bytes'] and provider_delta['bad']==0 and all(provider_delta[b]>=1 for b in bins),provider_delta
   deltas={}
   for old,new in ((ba,aa),(bb,ab)):
    o,n=old['wire'],new['wire'];ds={k:n[k]-o[k] for k in n if k!='node'}
    assert ds['tx_frames']>0 and ds['rx_frames']>0 and ds['auth_fail']==0 and all(v>=0 for v in ds.values()),ds
    deltas[new['node']]=ds
   nested_back=None
   if ss==1:
    proof=[x for x in logs if 'KCODE NEST_PROOF' in x]
    assert len(proof)==1 and metrics(proof[0])['data_loads']==1 and metrics(proof[0])['data_stores']==0 and metrics(proof[0])['data_restores']==1 and metrics(proof[0])['outer']==0 and metrics(proof[0])['inner']==0 and metrics(proof[0])['pc']==0x42784014 and metrics(proof[0])['sum']==1047552,proof
    nested_back=transfer(a,5,b)
   code_net=[dict(phase=re.search(r'phase=(\w+)',x).group(1),fields=metrics(x)) for x in logs if re.search(rf'KCODE NET mode={cm} sample={ss}(?: |$)',x)]
   assert code_net,logs
   code_rows.append(dict(mode=cm,sample=ss,nested_reset=prep,nested_back=nested_back,provider_delta=provider_delta,phases=phases,code_net=code_net,pcs=pcs,wire_total_includes_control_and_reopen=deltas,owner_stats=[aa['owner'],ab['owner']]))
  if code:
   checkdata(cmd(a,'FETCH',f'ORDFETCH {rr} 4096'),4096,add_total)
   v=cmd(b,'VERIFY',f'ORDVERIFY {rr} {add_total}');checkdata(v,4096,add_total);assert v['errors']==0
   post.extend((transfer(b,4,a),transfer(a,5,b)))
  summary.update(result='PASS',repeated_data=repeated,data_latency_us=data_latency,ordinary_latency_us={k:distribution([q['fields']['us'] for q in ordrows if q['op']=='FETCH' and q['fields']['status']==0 and q['fields']['bytes']==n]) for k,n in [('fetch4',4),('fetch4096',4096)]},fresh_apply_latency_us=distribution(apply_latency),ordinary_rows=ordrows,code_rows=code_rows,post_code_data=post,va=hex(av),steps=steps,ownership_after_each=stats,ownership_poll_samples=intermediate,synthetic_injections=inject,source='real ESP-NOW; private host pairing only; no data included in serial phase commands')
 except Exception as e:
  summary.update(result='FAIL',reason=str(e),unknown_write_not_retried=True)
  # Only a read-only stats request may be attempted after an ambiguous timeout.
  # Persist diagnostics without upgrading FAIL or reissuing writes/Flash commands.
  if isinstance(e,TimeoutError) and not any(getattr(l,'flush_probe_pending',False) for l in (a,b)):
   diag={}
   for l in (a,b):
    try:
     if l.h and l.h.is_open:
      n=l.send('STAT')
      diag[l.p]=l.wait(r'KNET .*',after=n,timeout=5).group(0)
    except Exception as probe:diag[l.p]='STAT no response: '+type(probe).__name__
   summary['timeout_readonly_diagnostic']=diag
  time.sleep(1);raise
 finally:
  a.close();b.close()
  (out/'summary.json').write_text(json.dumps(summary,indent=2));print('RESULT',summary['result'],out,flush=True)
if __name__=='__main__':
 if not __debug__:raise SystemExit('Run without -O: safety and outcome assertions are required')
 parser=argparse.ArgumentParser(description='Kernel dual-C61; no firmware programming; one use of each independently verified blank code cohort')
 parser.add_argument('mode',type=int,choices=[1,4,5],nargs='?',default=1)
 parser.add_argument('--port-a',required=True,help='independently identified USB serial port assigned node 1')
 parser.add_argument('--port-b',required=True,help='independently identified USB serial port assigned node 2')
 parser.add_argument('--mac-a',type=mac_value,required=True,help='independently verified node A MAC, not a secret key')
 parser.add_argument('--mac-b',type=mac_value,required=True,help='independently verified node B MAC, not a secret key')
 parser.add_argument('--log-root',type=Path,required=True,help='explicit local log directory, outside repository')
 parser.add_argument('--confirm-prepared-boards',action='store_true',help='confirm authorization, exclusive serial access, experimental image and backups; watchdog reset allowed')
 parser.add_argument('--confirm-blank-code-scratch',action='store_true',help='confirm node B exact selected scratch extent is exclusive and readback-verified all FF; existing guard is zero')
 parser.add_argument('--idle',action='store_true')
 parser.add_argument('--ordinary',action='store_true')
 parser.add_argument('--pairs',type=int,choices=range(0,21),default=0)
 parser.add_argument('--ordinary-samples',type=int,choices=range(1,33),default=1)
 parser.add_argument('--code',nargs='+',default=[],choices=('0:0','1:0','1:1','0:1'))
 args=parser.parse_args()
 if not args.confirm_prepared_boards:parser.error('explicit --confirm-prepared-boards required; this runner resets both devices')
 if args.port_a.casefold()==args.port_b.casefold() or args.mac_a==args.mac_b:parser.error('A and B must be distinct')
 if len(set(args.code))!=len(args.code):parser.error('do not repeat a code cohort')
 if args.idle and (args.ordinary or args.code or args.pairs):parser.error('idle does not run any benchmark')
 if args.code and not args.confirm_blank_code_scratch:parser.error('independent blank scratch and guard readback confirmation required')
 root=args.log_root.resolve()
 repo=Path(__file__).resolve().parents[2]
 if root==repo or repo in root.parents:parser.error('log root must be outside repository')
 root.mkdir(parents=True,exist_ok=True)
 out=root/('run-'+datetime.now().strftime('%Y%m%d-%H%M%S')+'-'+secrets.token_hex(3))
 out.mkdir()
 main(args.port_a,args.port_b,args.mac_a,args.mac_b,args.idle,args.mode,args.ordinary,tuple(tuple(map(int,x.split(':'))) for x in args.code),args.pairs,args.ordinary_samples)
