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
  if any(k in line for k in ('FULL ','P2CODE ','P2REOPEN ','P2COLD ','KDATA ','KCODE ','KNET ','KOWNER ')) or any(x in line.lower() for x in ('panic','assert failed','abort()','guru meditation','backtrace:','assertion','core  0')):print(self.p,line,flush=True)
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
     if any(x in line for x in ('FULL FAIL','KCODE FAIL','P2CODE FAIL','P2REOPEN FAIL','P2COLD FAIL','KDATA FAIL','KDATA BUSY','KDATA INVALID','KDATA POST','KDATA CANCELLED')) or 'Guru Meditation' in line or 'assert failed' in line or 'abort()' in line:raise RuntimeError(self.p+': '+line)
    if time.monotonic()>e:raise TimeoutError(f'{self.p} timeout waiting {pattern}')
    self.cv.wait(min(1,max(.01,e-time.monotonic())))
 def send(self,x):
  # Allow VFS stdout flushing and prior callback busy=false to settle.
  # A write command is sent exactly once. A timeout is never automatically retried.
  time.sleep(.25)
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
  l.wait(r'FULL NET .*',after=probe,timeout=max(.01,deadline-time.monotonic()))
  l.event('readonly_flush_resolved',expected_pattern=pattern,probe_after_line=probe)
  l.flush_probe_pending=False
  return m
def result(l,x,p,timeout=35):
 n=l.send(x);m=wait_outcome(l,p,n,timeout,2.7);return m.group(0)
def metrics(line):
 return {k:int(v,16 if k in ('pc','hash','va') else 10) for k,v in re.findall(r'([a-z_0-9]+)=(-?[0-9a-f]+)(?=\s|$)',line)}


def full_metrics(line):
    return {k:int(v,16 if k in ('va','pa','last_pc','refsig') or k.startswith(('hash','pc')) else 10) for k,v in re.findall(r'([a-z_0-9]+)=(-?[0-9a-f]+)(?=\s|$)',line)}

def main(args):
    a,b=Link(args.port_a,'A',args.mac_a),Link(args.port_b,'B',args.mac_b)
    summary={'result':'NOT_RUN','run':args.run,'owner_policy':args.owner_policy,'steps':[],'stats':[]}
    try:
        with ThreadPoolExecutor(2) as pool:list(pool.map(lambda x:x.boot(),[a,b]))
        modes=[l.wait(r'FULL (?:SELECT manual=1 p0=1 p2=1|READY va=[0-9a-f]+ mmu=16384 manual=1)',timeout=60).group(0) for l in (a,b)]
        assert ('SELECT' in modes[0]) == ('SELECT' in modes[1]), 'mixed fixture images'
        if 'SELECT' in modes[0]:
            mode='MODE P2' if args.code_only or args.reopen_only or args.cold_footer_only else 'MODE P0'
            mode+= {'deadline':'','legacy-scan':' LEGACY','tick':' TICK'}[args.owner_policy]
            for l in (a,b):l.send(mode)
        elif args.owner_policy!='deadline':raise RuntimeError('combined fixture required to select owner comparison policy')
        if args.code_only or args.reopen_only or args.cold_footer_only:
            assert 'SELECT' in modes[0], 'P2-enabled fixture required'
            for l in (a,b):l.wait(r'FULL READY_CODE logical=10000000 manual=1 no_guard=1',timeout=60)
            summary['p2_only_no_pma']=True
        else:
            caps=[full_metrics(l.wait(r'PAIR CAP va=.*',timeout=60).group(0)) for l in (a,b)]
            vas=[int(l.wait(r'FULL READY va=([0-9a-f]+) mmu=16384 manual=1',timeout=60).group(1),16) for l in (a,b)]
            assert vas[0]==vas[1] and vas[0]%1048576==0,vas
            for cap in caps:assert cap['bytes']==1048576 and cap['mmu']==16384 and cap['pages']==64 and cap['contiguous']==1,cap
            summary['caps']=caps
        if not args.run:
            summary['result']='MANUAL_IDLE';return
        pmk,lmk=secrets.token_hex(16),secrets.token_hex(16);epoch=int(time.time()*1000000)
        for l in (a,b):l.hide=[pmk,lmk,a.mac,b.mac]
        a.send(f'RUN 1 {b.mac} {pmk} {lmk} {epoch}');b.send(f'RUN 2 {a.mac} {pmk} {lmk} {epoch+1}')
        a.wait(r'FULL ONLINE node=1',timeout=60);b.wait(r'FULL ONLINE node=2',timeout=60)
        def run_code():
            # Both physical scratch ranges explicitly authorized and independently checked by fixture.
            # Any failure is terminal; never repeat a code cohort against used media.
            records=[]
            for mode in (0,1):
                prev=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'))
                n=b.send(f'P2CODE {mode}');wait_outcome(b,rf'P2CODE PASS mode={mode} value=43',n,180,25)
                phases={};expected=['START','COLD','HOT1000','SCAN','REOPEN']+(['RETIRE','REUSE','RESCAN','REOPEN2'] if mode else [])
                for phase in expected:
                    rows=[l for l in b.data[n:] if l.startswith(f'P2CODE {phase} ')]
                    assert len(rows)==1,(mode,phase,len(rows));row=full_metrics(rows[0]);assert row['mode']==mode and row['status']==0 and row['value']==(0 if phase in ('START','SCAN','RETIRE','RESCAN') else 43),(phase,row);phases[phase]=row
                cold=phases['COLD'];hot=phases['HOT1000'];scan=phases['SCAN'];reop=phases['REOPEN']
                assert (cold['faults'],cold['downloads'],cold['pull_bytes'],cold['pull_calls'],cold['program_calls'],cold['program_bytes'],cold['erase_sectors'])==(2,2,32504,8,8,32768 if mode else 42872,0 if mode else 12),cold
                assert hot['faults']==cold['faults'] and hot['pull_calls']==cold['pull_calls'] and hot['program_calls']==cold['program_calls'],hot
                assert scan['recovered']==2 and scan['downloads']==scan['program_calls']==scan['erase_calls']==0,scan
                assert (reop['faults'],reop['flash_hits'],reop['downloads'],reop['pull_bytes'],reop['pull_calls'],reop['program_calls'],reop['erase_calls'])==(2,2,0,0,8,0,0),reop
                if mode:
                    assert phases['START']['scanned']==64 and phases['START']['free']==64 and scan['scanned']==64 and scan['free']==62 and scan['live']==2,(phases['START'],scan)
                    retire=phases['RETIRE'];reuse=phases['REUSE'];rescan=phases['RESCAN'];reopen2=phases['REOPEN2']
                    assert (retire['program_calls'],retire['program_bytes'],retire['erase_sectors'],retire['free'],retire['live'])==(1,4,4,63,1),retire
                    assert (reuse['downloads'],reuse['pull_bytes'],reuse['pull_calls'],reuse['program_calls'],reuse['program_bytes'],reuse['erase_sectors'])==(1,16252,12,5,16388,4),reuse
                    assert rescan['scanned']==64 and rescan['recovered']==2 and rescan['program_calls']==0,rescan
                    assert reopen2['downloads']==0 and reopen2['flash_hits']==2 and reopen2['pull_calls']==12 and reopen2['program_calls']==0,reopen2
                post=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'));diff={k:post[k]-prev[k] for k in post if k in prev}
                assert diff['bad']==0 and diff['served_requests']>= (12 if mode else 8) and diff['served_bytes']>= (48756 if mode else 32504),diff
                for page in (1,2):
                    for chunk in range(4):assert diff[f'p{page}c{chunk}'] >= (2 if mode and page==1 else 1),diff
                records.append({'mode':mode,'phases':phases,'provider_delta':diff});summary['code']=records
        if args.code_only:
            run_code();summary['result']='CODE_PASS';return
        if args.cold_footer_only:
            # Explicitly approved fresh Footer-only receiver. This is the sole mutating P2 command.
            prev=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'))
            n=b.send('P2COLD');wait_outcome(b,r'P2COLD PASS(?: |$)',n,180,25)
            phases={};net={}
            for phase in ('START','COLD','HOT1000','SCAN','REOPEN'):
                matches=[line for line in b.data[n:] if line.startswith(f'P2CODE {phase} ')]
                assert len(matches)==1,(phase,len(matches));row=full_metrics(matches[0]);assert row['mode']==1 and row['status']==0 and row['value']==(0 if phase in ('START','SCAN') else 43),(phase,row);phases[phase]=row
                wire=[line for line in b.data[n:] if line.startswith('P2CODE NET ') and f' phase={phase} ' in line]
                assert len(wire)==1,(phase,wire);net[phase]=full_metrics(wire[0])
            chain=full_metrics(b.wait(r'P2COLD CHAIN .*',after=n,timeout=15).group(0))
            assert chain['whole_calls']==2 and chain['legacy_calls']==0 and chain['bytes']==32504 and chain['expected_rpc']==8 and chain['fixed_batch']==4096,chain
            start=phases['START'];cold=phases['COLD'];hot=phases['HOT1000'];scan=phases['SCAN'];reop=phases['REOPEN']
            assert start['scanned']==64 and start['free']==64 and start['program_calls']==start['erase_calls']==0,start
            assert (cold['faults'],cold['downloads'],cold['pull_bytes'],cold['pull_calls'],cold['whole_calls'],cold['program_calls'],cold['program_bytes'],cold['erase_sectors'])==(2,2,32504,0,2,8,32768,0),cold
            assert hot['faults']==cold['faults'] and hot['pull_calls']==0 and hot['whole_calls']==2 and hot['program_calls']==8 and hot['erase_calls']==0,hot
            assert scan['scanned']==64 and scan['free']==62 and scan['live']==scan['recovered']==2 and scan['downloads']==scan['program_calls']==scan['erase_calls']==0,scan
            assert (reop['faults'],reop['flash_hits'],reop['downloads'],reop['pull_bytes'],reop['pull_calls'],reop['whole_calls'],reop['program_calls'],reop['erase_calls'])==(2,2,0,0,0,2,0,0),reop
            assert not any(line.startswith(('P2CODE RETIRE ','P2CODE REUSE ')) for line in b.data[n:]),'unexpected retirement/reuse'
            post=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'));diff={k:post[k]-prev[k] for k in post if k in prev}
            assert diff['bad']==0 and diff['served_requests']>=8 and diff['served_bytes']>=32504,diff
            for pg in (1,2):
                for chunk in range(4):assert diff[f'p{pg}c{chunk}']>=1,diff
            summary['cold_footer']={'phases':phases,'wire':net,'chain':chain,'provider_delta':diff};summary['result']='COLD_FOOTER_PASS';return
        if args.reopen_only:
            # Previously committed Footer fixture, strict read-only backend; never issue P2CODE.
            rows=[]
            for lazy in (0,1):
                prev=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'))
                n=b.send(f'P2REOPEN {lazy}')
                passed=full_metrics(wait_outcome(b,rf'P2REOPEN PASS lazy={lazy} .*',n,30,12).group(0))
                scan=full_metrics(b.wait(rf'P2REOPEN SCAN lazy={lazy} .*',after=n,timeout=10).group(0))
                assert scan['lazy']==lazy and scan['live']==scan['recovered']==2 and scan['writes']==scan['erases']==0,scan
                assert (scan['free'],scan['pending'])==((0,62) if lazy else (62,0)),scan
                assert passed['lazy']==lazy and passed['value']==43 and passed['faults']==passed['hits']==2 and passed['downloads']==passed['writes']==passed['erases']==0,passed
                post=full_metrics(result(a,'P2CODESTAT',r'P2CODE PROVIDER .*'))
                for k in ['served_requests','served_bytes','bad']+[f'p{p}c{c}' for p in (1,2) for c in range(4)]:assert post[k]==prev[k],(prev,post)
                rows.append({'lazy':lazy,'scan':scan,'run':passed,'provider_before':prev,'provider_after':post});summary['reopen']=rows
            summary['result']='REOPEN_PASS';return
        def stats(l):
            def snapshot(n):
                snap=full_metrics(l.wait(r'FULL STAT .*',after=n,timeout=15).group(0));deny=full_metrics(l.wait(r'FULL DENY .*',after=n,timeout=15).group(0))
                owner=full_metrics(l.wait(r'FULL OWNER .*',after=n,timeout=15).group(0))
                for name in ('POLLS','SCANS','SKIPS'):
                    row=full_metrics(l.wait(rf'FULL {name} .*',after=n,timeout=15).group(0));assert row['node']==snap['node'];owner[name.lower()]=[row[f's{i}'] for i in range(7)]
                wire=full_metrics(l.wait(r'FULL NET .*',after=n,timeout=15).group(0))
                assert snap['active']==0 and deny['wide']==1 and not any(deny[f'c{i}'] for i in range(3)),(snap,deny)
                assert owner['node']==snap['node']==wire['node'] and owner['policy']=={'deadline':0,'legacy-scan':1,'tick':2}[args.owner_policy],owner
                if args.owner_policy!='deadline':assert owner['cached']==0 and not any(owner['skips']),owner
                snap['wire']=wire;snap['owner']=owner;return snap
            n=l.send('STAT')
            try:return snapshot(n)
            except TimeoutError:
                # Read-only telemetry may be sampled again; never repeat DO/other actions.
                l.event('readonly_stats_resample');return snapshot(l.send('STAT'))
        def pair_stats():return [stats(a),stats(b)]
        if args.idle_sample_ms:
            idle_before=pair_stats();started=time.monotonic();time.sleep(args.idle_sample_ms/1000);idle_after=pair_stats()
            summary['owner_idle_sample']={'requested_ms':args.idle_sample_ms,'observed_ms':round((time.monotonic()-started)*1000,3),'before':idle_before,'after':idle_after}
        n=a.send('FILL');wait_outcome(a,r'FULL FILLED pages=256 .*',n,240,90)
        alloc={}
        for line in a.data[n:]:
            if line.startswith('FULL ALLOC '):
                row=full_metrics(line);pg=row['page'];assert pg not in alloc and row['gen']>0 and row['va']==vas[0]+4096*pg,row;alloc[pg]=row['gen']
        assert set(alloc)==set(range(256)),len(alloc)
        def scoped(l,op,ver,pages,gens=None):
            gens=gens if gens is not None else [alloc[pg] for pg in pages]
            seq=getattr(l,'do_seq',0)+1;l.do_seq=seq
            signature=2166136261
            for pg,gen in zip(pages,gens):
                signature=((signature^pg)*16777619)&0xffffffff
                signature=((signature^gen)*16777619)&0xffffffff
            p=' '.join(f'{pg}:{gen}' for pg,gen in zip(pages,gens));n=l.send(f'DO {seq} {op} {ver} {len(pages)} {p}')
            def patterns(replay):
                base=rf'node=\d+ seq={seq} replay={replay} '
                return ([rf'FULL NEG {base}.*'] if op==4 else [rf'FULL STEP {base}.*',rf'FULL SPAN {base}pass=0 .*',rf'FULL SPAN {base}pass=1 .*'])
            original=[];first_deadline=time.monotonic()+(15 if op==4 else 12)
            try:
                for pat in patterns(0):original.append(full_metrics(l.wait(pat,after=n,timeout=max(.01,first_deadline-time.monotonic())).group(0)))
                rows=original
            except TimeoutError:
                # Read-only exact completed-result replay. Never retransmit DO.
                l.event('last_readonly_recovery',seq=seq,received=len(original),expected=len(patterns(0)))
                probe=l.send(f'LAST {seq}');deadline=time.monotonic()+75;rows=[]
                for pat in patterns(1):rows.append(full_metrics(l.wait(pat,after=probe,timeout=max(.01,deadline-time.monotonic())).group(0)))
                for x,y in zip(original,rows):
                    assert {k:v for k,v in x.items() if k!='replay'}=={k:v for k,v in y.items() if k!='replay'},(x,y)
                summary.setdefault('last_recoveries',[]).append({'node':rows[0]['node'],'seq':seq,'original_rows':len(original),'replayed_rows':len(rows)})
            expected_node=1 if l is a else 2
            assert rows[0]['seq']==seq and rows[0]['node']==expected_node and rows[0]['refsig']==signature,(rows[0],signature)
            for r in rows[1:]:assert r['seq']==seq and r['node']==expected_node,r
            if op!=4:assert rows[0]['op']==op and rows[0]['version']==ver and rows[0]['pages']==len(pages),rows[0]
            return rows[0],rows[1:]
        def step(l,op,ver,pages,tag):
            row,spans=scoped(l,op,ver,pages)
            assert row['status']==0 and row['errors']==0 and row['n0']==row['n1']==1024*len(pages) and row['hash0']==row['hash1'],row
            for i,span in enumerate(spans):
                assert span['csr']==span['wide']==1 and row[f'r{i}']==row[f'l{i}']+row[f's{i}'],(row,span)
                union=set()
                for j in range(3):
                    first,c=span[f'f{j}'],span[f'c{j}'];assert not c or (c&(c-1)==0 and first%c==0),span
                    sub=set(range(first,first+c));assert not sub&union,span;union|=sub
                assert union<=set(pages),(span,pages)
            after=pair_stats();summary['steps'].append({'tag':tag,'pages':pages,'step':row,'spans':spans,'stats':after});return row,spans,after
        before=pair_stats();summary['owner_after_fill']=before
        row,spans,after=step(a,1,1,[0,1,2,3],'buddy4')
        assert row['r0']==1 and row['r1']==0 and any(spans[1][f'f{k}']==0 and spans[1][f'c{k}']==4 for k in range(3)),(row,spans)
        assert after[0]['published']==before[0]['published'] and after[1]['data_tx']==before[1]['data_tx'],(before,after)
        row,spans,after=step(a,1,1,[5,6],'nonbuddy')
        assert row['r0']==row['r1']==0 and sorted(s['c0']+s['c1']+s['c2'] for s in spans)==[2,2],spans
        for k in range(3):assert spans[1][f'c{k}']<=1,spans
        # Narrow compatibility gate: actual owner read/write/restore, then peer fetch on page5.
        before=pair_stats()
        def copy_metrics(line):
            return {k:int(v,16 if k in ('old','changed','final','expected','value') else 10) for k,v in re.findall(r'([a-z_0-9]+)=(-?[0-9a-f]+)(?=\s|$)',line)}
        local=copy_metrics(result(a,f'COPY 0 5 {alloc[5]}',r'FULL COPY .*'))
        assert local['node']==1 and local['fetch']==0 and all(local[k]==0 for k in ('read','write','check','restore','verify')) and local['old']==local['expected']==local['final'] and local['changed']==local['old']^0x5a5aa5a5,local
        remote=copy_metrics(result(b,f'COPY 1 5 {alloc[5]}',r'FULL COPY .*'))
        assert remote['node']==2 and remote['fetch']==1 and remote['status']==0 and remote['value']==remote['expected']==local['expected'],remote
        after=pair_stats();assert after[0]['published']==before[0]['published'] and after[1]['published']==before[1]['published'],(before,after)
        summary['copy_compat']={'local':local,'remote':remote,'stats':after}
        step(a,1,1,[8,16,24],'init_spread');step(a,1,1,[127,255],'init_boundary')
        before=pair_stats();row,spans,after=step(a,3,1,[0,8,16,24],'l2_rotate')
        assert row['r0']>=1 and row['r1']>0 and after[0]['published']==before[0]['published'] and after[1]['data_tx']==before[1]['data_tx'],(row,before,after)
        def migrate(pg):
            before=pair_stats();r,_,after=step(b,2,1,[pg],'b_write')
            assert r['r0']==1 and r['r1']==0 and after[1]['published']==before[1]['published']+1 and after[0]['data_tx']>=before[0]['data_tx']+1,(r,before,after)
            before=after;r,_,after=step(a,3,2,[pg],'a_reacquire')
            assert r['r0']==1 and r['r1']==0 and after[0]['published']==before[0]['published']+1 and after[1]['data_tx']>=before[1]['data_tx']+1,(r,before,after)
        migrate(1);step(a,3,1,[0,2,3],'neighbors_after_middle_move');migrate(255)
        before=pair_stats();r,_,after=step(b,2,1,[8,16,24,127],'b_spread_write')
        assert after[1]['published']==before[1]['published']+4 and r['r0']>=4,(r,before,after)
        before=after;r,_,after=step(a,3,2,[8,16,24,127],'a_spread_reacquire')
        assert after[0]['published']==before[0]['published']+4 and r['r0']>=4,(r,before,after)
        initial=summary['owner_after_fill']
        ack_delta={k:sum(after[i]['wire'][k]-initial[i]['wire'][k] for i in range(2)) for k in ('p2p_implicit_ack_tx','p2p_implicit_ack_rx')}
        assert all(v>=0 for v in ack_delta.values()),ack_delta
        summary['implicit_ack_positive']={'delta':ack_delta,'observed':all(v>0 for v in ack_delta.values()),'note':'Actual suppressed source ACK and completed target request; counters may differ under retries.'}
        if args.negative:
            # Prove every declared ref is validated BEFORE any local pregrant:
            # the first ref is valid, but the duplicate second ref invalidates the entire scope.
            prior=pair_stats();duplicate,_=scoped(a,4,1,[5,5]);after=pair_stats()
            assert duplicate['status']!=0 and duplicate['n']==duplicate['restores']==0 and after[0]['grants']==prior[0]['grants'],(duplicate,prior,after)
            summary['steps'].append({'tag':'duplicate_after_valid_ref','step':duplicate,'stats':after})
            def negative(gen,tag):
                before=pair_stats();row,_=scoped(b,4,2,[255],[gen]);after=pair_stats()
                assert row['status']!=0 and row['n']==row['restores']==0 and after[1]['published']==before[1]['published'] and after[0]['data_tx']==before[0]['data_tx'],(row,before,after)
                summary['steps'].append({'tag':tag,'step':row,'stats':after})
            negative(alloc[255]+1,'stale_generation')
            for locking in (1,):
                row=full_metrics(result(a,f'LOCK 255 {alloc[255]} {locking}',r'FULL LOCK .*'));assert row['status']==0 and row['locked']==locking,row
            negative(alloc[255],'locked_source')
            row=full_metrics(result(a,f'LOCK 255 {alloc[255]} 0',r'FULL LOCK .*'));assert row['status']==0 and row['locked']==0,row
            step(a,3,2,[255],'locked_source_content_intact')
        if args.p2:run_code()
        summary['end']=after;summary['result']='PASS'
    except BaseException as exc:
        summary['result']='FAIL';summary['error_type']=type(exc).__name__;summary['error']=str(exc);raise
    finally:
        for l in (a,b):l.close()
        (out/'summary.json').write_text(json.dumps(summary,indent=2),encoding='utf-8')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description='Manual 256-page C61 proof; no flashing or automatic retry')
    parser.add_argument('--idle-sample-ms',type=int,default=500,help='P0 only: bounded owner idle counter sample before FILL (0 disables)')
    parser.add_argument('--owner-policy',choices=('deadline','legacy-scan','tick'),default='deadline',help='same App comparison: production optimized, production deadline old full scan, or old 1ms tick/full scan')
    parser.add_argument('--port-a',required=True);parser.add_argument('--port-b',required=True)
    parser.add_argument('--mac-a',required=True,type=mac_value);parser.add_argument('--mac-b',required=True,type=mac_value)
    parser.add_argument('--out',required=True,type=Path);parser.add_argument('--run',action='store_true',help='explicitly execute RAM-only P0 test')
    parser.add_argument('--negative',action='store_true',help='after all positive phases, stale/lock negative checks; no Flash writes')
    parser.add_argument('--code-only',action='store_true',help='requires separately authorized blank P2 Flash regions; only explicit P2-enabled App')
    parser.add_argument('--cold-footer-only',action='store_true',help='explicit authorized fresh Footer-only area; one whole-page cold cohort, no retire/reuse')
    parser.add_argument('--reopen-only',action='store_true',help='existing committed Footer cache; read-only eager/lazy comparison, no P2CODE')
    parser.add_argument('--p2',action='store_true',help='perform explicitly authorized P2 code A/B after P0; requires P2-enabled App and blank scratch')
    args=parser.parse_args();assert args.port_a!=args.port_b and args.mac_a!=args.mac_b
    if args.code_only or args.p2 or args.reopen_only or args.cold_footer_only:assert args.run,'explicit --run required'
    assert 0<=args.idle_sample_ms<=5000,'bounded idle sample'
    assert sum(bool(x) for x in (args.code_only,args.p2,args.reopen_only,args.cold_footer_only))<=1,'choose one P2 mode'
    assert not((args.reopen_only or args.cold_footer_only) and args.negative),'P2-only runs no P0 negatives'
    out=args.out;out.mkdir(parents=True,exist_ok=False);main(args)
