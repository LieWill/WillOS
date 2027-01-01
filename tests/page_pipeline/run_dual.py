#!/usr/bin/env python3
"""Manual, RAM-only benchmark. Run on the attached Windows host after flashing
two explicitly verified boards. Reads no Flash and writes no firmware; reset
only via prior known Board helper. No pairing secret in logs/artifacts.
No host or cross-MCU timestamps enter latency distributions."""
import argparse, json, math, time, statistics, secrets, importlib.util
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
def perc(v,p):
    return sorted(v)[max(0,math.ceil(p*len(v))-1)] if v else None
def aggregate(values):
    return dict(n=len(values), mean_us=round(statistics.mean(values),3), p50_us=perc(values,.50), p95_us=perc(values,.95), max_us=max(values)) if values else dict(n=0)
def fields(line):
    return {k:int(v) for word in line.split() if '=' in word for k,v in (word.split('=',1),)}
def main():
    p=argparse.ArgumentParser()
    p.add_argument('identity_dir',type=Path,help='directory containing two verified <port>-flash-id.log ')
    p.add_argument('out',type=Path)
    p.add_argument('--ports',nargs=2,required=True)
    p.add_argument('--modes',nargs='+',type=int,choices=(0,1,2,3),default=[0,3,3,0],help='old build: only 0; candidate ABBA')
    p.add_argument('--widths',nargs='+',type=int,choices=(1,2,4),default=[1,2,4])
    p.add_argument('--cycles',type=int,default=12,help='each cycle has two complete directions')
    p.add_argument('--mix',nargs='+',type=int,choices=(0,1),default=[0,1])
    p.add_argument('--gap-ms',type=int,default=4,help='host quiet gap; NOT MCU latency')
    p.add_argument('--trace',action='store_true',help='optional trace for each case; bounded 6144 records, overflow rejected')
    p.add_argument('--last-replay',action='store_true',help='candidate firmware only; re-emit cached batch statistics if required, never reruns migration')
    p.add_argument('--final-ready',action='store_true')
    a=p.parse_args()
    assert 1<=a.cycles<=128 and 0<=a.gap_ms<=1000
    spec=importlib.util.spec_from_file_location("board_helper",Path(__file__).resolve().parents[1]/"short_latency"/"run_dual.py")
    helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)
    a.out.mkdir(parents=True,exist_ok=False)
    if len(set(a.ports))!=2:raise ValueError("Use different explicit serial ports")
    boards=[helper.Board(port,helper.identity_ref(port,a.identity_dir),a.out) for port in a.ports]
    if boards[0].mac==boards[1].mac:raise ValueError("Use different verified devices")
    pmk,lmk=secrets.token_hex(16),secrets.token_hex(16)
    epoch=time.time_ns()//1000000;gen=epoch+2
    def cmd(b,tx,rx,timeout=20):
        b.send(tx);return b.until(rx.encode(),timeout)
    def start(b,i):
        b.send(f'RUN {i+1} {boards[1-i].mac} {pmk} {lmk} {epoch+i} 0')
        b.until(b'ST RTREADY',40)
    def stat(b,t):
        # Only this read-only command may be repeated. Never rerun a BENCH or FILL.
        needed={'mode','node','tx','rx','retries','frozen','waiting','queries','published','migration_bytes','acquire_conf'}
        for _ in range(4):
            try:
                vals=fields(cmd(b,f'STAT {t}',f'ST STAT {t} ',3))
                if needed<=vals.keys():return vals
            except (TimeoutError, ValueError):
                pass
        raise TimeoutError(f'{b.port}: missing complete read-only STAT {t} after 4 attempts')
    def settle():
        until=time.monotonic()+5
        while time.monotonic()<until:
            sc=[stat(b,999999) for b in boards]
            if all(s['waiting']==0 and s['frozen']==0 for s in sc):return
            time.sleep(.04)
        raise AssertionError('handoff did not quiesce; preserve uncertainty and abort')
    def harvest(b,op,width):
        pages={}
        def collect(timeout):
            end=time.monotonic()+timeout
            while time.monotonic()<end:
                line=b.until(b'ST ',max(.1,end-time.monotonic()))
                if line.startswith(f'ST PAGE {op} '):
                    try:
                        item=fields(line)
                        if 0<=item['idx']<width and {'page','rc','end_us','elapsed_us','attempts','busy'}<=item.keys():pages[item['idx']]=item
                    except (KeyError,ValueError,IndexError):
                        continue
                elif line.startswith(f'ST BATCH {op} '):
                    try:
                        values=fields(line)
                    except (KeyError,ValueError,IndexError):
                        continue
                    if {'node','width','ver','acquired_us','verify_us','signal_us','errors'}<=values.keys():return values
            raise TimeoutError('no complete batch record')
        replayed=False
        try:batch=collect(18)
        except TimeoutError:
            if not a.last_replay:raise
            b.send(f'LAST {op}');batch=collect(8);replayed=True
        missing=sorted(set(range(width))-pages.keys())
        return batch,list(pages.values()),missing,replayed
    all_cases=[]
    try:
        with ThreadPoolExecutor(2) as ex:list(ex.map(lambda b:b.reset(),boards))
        if a.final_ready:
            print('both ST READY, no RUN');return
        with ThreadPoolExecutor(2) as ex:list(ex.map(lambda x:start(*x),[(b,i) for i,b in enumerate(boards)]))
        for i,b in enumerate(boards):
            b.until(f'ST STATE {i+1} 1'.encode(),45)
            cmd(b,f'GEN {gen}','ST GEN');cmd(b,'DEFINE','ST DEFINE')
        for i in range(4):
            line=cmd(boards[0],f'ALLOC {i}',f'ST ALLOC {i} ',8)
            pg,generation=map(int,line.split()[-2:])
            cmd(boards[1],f'REF {i} {pg} {generation}',f'ST REF {i}')
        tag=0
        for cohort,mode in enumerate(a.modes):
            settle()
            for b in boards:
                result=cmd(b,f'OPT {cohort} {mode}',f'ST OPT {cohort} ')
                assert result.split()[-2:]==[str(mode),'1'],result
            for width in a.widths:
                for mix in a.mix:
                    tag+=1;case=f'{cohort:02d}-m{mode}-w{width}-mix{mix}'
                    for b in boards:
                        b.log.close();b.log=(a.out/f'{case}-{b.port}.log').open('wb')
                    version=1+1000*tag
                    cmd(boards[0],f'FILL {tag} {version}',f'ST FILL {tag}')
                    settle();before=[stat(b,tag) for b in boards]
                    if a.trace:
                        for b in boards:cmd(b,'ARM','ST ARMED')
                    samples=[]
                    for n in range(a.cycles):
                        for direction in (1,0):
                            b=boards[direction];op=1000*tag+2*n+direction
                            b.send(f'BENCH {op} {width} {version} {mix}')
                            batch,pages,missing,replayed=harvest(b,op,width)
                            assert batch['errors']==0 and batch['width']==width and batch['ver']==version and all(x['rc']==0 for x in pages), (batch,pages)
                            # BATCH errors=0 is emitted only after all pages were acquired and all bytes verified.
                            # Missing detail lines are explicitly omitted from per-page distributions.
                            if missing:print('MISSING_PAGE_DETAIL',op,missing,flush=True)
                            if replayed:print('REPLAYED_STATS_ONLY',op,flush=True)
                            samples.append(dict(batch=batch,pages=pages,missing_page_detail=missing,replayed_stats=replayed));version+=1
                            if a.gap_ms:time.sleep(a.gap_ms/1000)
                    settle();after=[stat(b,tag) for b in boards]
                    delta=[{k:v-before[i][k] for k,v in st.items() if k not in ('node','mode','frozen','waiting')} for i,st in enumerate(after)]
                    if a.trace:
                        for b in boards:
                            end=cmd(b,'DUMP','ST END',60)
                            assert 'overflow=0' in end,end
                    summary=dict(case=case,mode=mode,width=width,mix=mix,cohort=cohort,
                                 batches=aggregate([x['batch']['acquired_us'] for x in samples]),
                                 per_page_from_batch_begin=aggregate([p['end_us'] for x in samples for p in x['pages']]),
                                 per_page_after_submission=aggregate([p['elapsed_us'] for x in samples for p in x['pages']]),
                                 mixed_signal=aggregate([x['batch']['signal_us'] for x in samples if mix]),
                                 missing_page_detail=sum(len(x['missing_page_detail']) for x in samples),replayed_stats=sum(x['replayed_stats'] for x in samples),
                                 verification_bytes=width*4096*len(samples),before=before,after=after,deltas=delta,samples=samples)
                    all_cases.append(summary)
                    (a.out/'summary.json').write_text(json.dumps(all_cases,indent=2),encoding='utf-8')
                    print(case,summary['batches'],summary['mixed_signal'],flush=True)
        print('COMPLETE',len(all_cases),'all full-page bytes verified',flush=True)
    finally:
        for b in boards:b.close()
if __name__=='__main__':main()
