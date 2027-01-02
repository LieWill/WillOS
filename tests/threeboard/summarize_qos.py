from pathlib import Path
import argparse, collections, csv, json, math, statistics, re
from collections import Counter
ROOT=Path('.')  # supply --root with the parent of the two capture folders
DIRS=('bench-3c61-qos-20270103','bench-3c61-qos-narrow-20270103')
PAIRS={'fixed','fixed2','fixed_mixed','bidi','bidi_mixed'}
METRICS=('tx','rx','txbytes','rxbytes','retries','rto1','rtobulk','fast','fragt','acks','windows','busy','sdkbusy','macfail','auth','drop','acquired','data_tx','published','taken','queries','frozen_retries','receipt_waits','receipt_wakes','receipt_drains','receipt_drain_hits','headroom_enter','headroom_leave','headroom_refused','headroom_credit_released','headroom_active_us','qos_short_boosts','qos_peer_switches','qos_fresh_deferred','action_runs','action_pressure_yields','bundle','bundleitx')
OPS=('signal_us','lock_us','unlock_us')
def stats(xs):
    if not xs:return (None,None,None)
    s=sorted(xs)
    return statistics.mean(s)/1000,s[math.ceil(.5*len(s))-1]/1000,s[math.ceil(.95*len(s))-1]/1000
def local(r):return max(f['batch']['acquired_us'] for f in r['flows'])
def schedule(n,b):
    chunks=[]
    left=n
    while left:
        k=min(b,left//2)
        if k:
            chunks.append(([0]*k+[1]*k+[1]*k+[0]*k,True));left-=2*k
        else:
            chunks.append(([0,1],False));left-=1
    return chunks
def role_profile(rows):
    return Counter((r['role'],tuple(sorted((f['node'],tuple(f['sources']),f['mix'],f['syncpeer'],len(f['pages'])) for f in r['flows']))) for r in rows)
def block_check(rows,n,role_mod):
    order=[r['variant'] for r in rows]
    opts=[b for b in range(1,n+1) if [v for p,_ in schedule(n,b) for v in p]==order]
    if not opts:raise ValueError('not exact ABBA order')
    # Different requested sizes can produce exactly the same schedule if final
    # block is short. In that case the first is the actual observed block size.
    b=opts[0];wins=total=tail=unmatched=0;cursor=0
    for pattern,abba in schedule(n,b):
        seg=rows[cursor:cursor+len(pattern)];cursor+=len(pattern)
        if not abba:tail+=1;continue
        aa=[r for r in seg if r['variant']==0];bb=[r for r in seg if r['variant']==1]
        # Direction/role schedules are generated separately on each arm.
        if Counter(r['role'] for r in aa)!=Counter(r['role'] for r in bb) or role_profile(aa)!=role_profile(bb):
            unmatched+=1;continue
        total+=1
        if statistics.mean(map(local,bb))<statistics.mean(map(local,aa)):wins+=1
    for var in (0,1):
        assert [r['role'] for r in rows if r['variant']==var]==[i%role_mod for i in range(n)]
    return b,wins,total,tail,unmatched
def rows_for(s,name):
    v=s['cohorts'][name];rows=v['rows'];n=s['batches'];roster=s['roster'];modes=v['variants']
    if len(rows)!=2*n or Counter(r['variant'] for r in rows)!=Counter({0:n,1:n}):raise ValueError('incomplete')
    if name not in s.get('completed',[]) or 'aggregate' not in v:raise ValueError('not checkpointed')
    checks=[c for c in s.get('owner_checks',[]) if c['cohort']==name]
    if Counter(c['boundary'] for c in checks)!=Counter({'before':1,'after':1}):raise ValueError('owner check missing')
    for c in checks:
        masks=c['actual'];assert masks==c['expected'] and len(masks)==roster and sum(x.bit_count() for x in masks)==6
        assert all(not masks[i]&masks[j] for i in range(roster) for j in range(i+1,roster))
    for r in rows:
        assert r['mode']==modes[r['variant']] and r['workload']==name and len(r['delta'])==roster
        expected=Counter()
        for f in r['flows']:
            b=f['batch'];assert b['errors']==0 and len(f['pages'])==len(f['sources'])==b['width'] and f['node']==b['node']-1
            assert all(p['rc']==0 and p['elapsed_us']==p['end_us']-p['start_us']>=0 for p in f['pages'])
            expected[f['node']]+=len(f['pages'])
        assert all(d['published']==expected[i] and d['auth']==0 and all(x>=0 for x in d.values()) for i,d in enumerate(r['delta']))
        for st in r['before']+r['after']:
            assert st['mode']==r['mode']
    b,wins,blocks,tail,unmatched=block_check(rows,n,2 if name in PAIRS else 3)
    return rows,(b,wins,blocks,tail,unmatched)
def arm_metrics(rows):
    pages=[];flow=collections.defaultdict(list);ops={k:[] for k in OPS};host=[];loc=[];c=Counter()
    for r in rows:
        loc.append(local(r));host.append(r['host_wall_us'])
        for f in r['flows']:
            for source,p in zip(f['sources'],f['pages']):
                x=p['elapsed_us'];pages.append(x);flow[(source,f['node'])].append(x)
            if f['mix']:
                for k in OPS:
                    assert f['batch'][k]>=0;ops[k].append(f['batch'][k])
        for d in r['delta']:c.update(d)
    rates=[len(v)*4e6/sum(v) for v in flow.values() if sum(v)>0]
    jain=sum(rates)**2/(len(rates)*sum(x*x for x in rates)) if rates else None
    snaps=[st for r in rows for st in r['before']+r['after']]
    cp=[]
    for i in range(len(rows[0]['cpu'])):
        ss=[r['cpu'][i] for r in rows]
        valid=all(x['valid'] and 0<=x['idle']<=x['total'] and x['total']>0 for x in ss)
        total=sum(x['total'] for x in ss);idle=sum(x['idle'] for x in ss)
        split=valid and all(0<=x['owner']<=x['total']-x['idle'] and 0<=x['wifi']<=x['total']-x['idle'] and x['owner']+x['wifi']<=x['total']-x['idle'] for x in ss)
        cp.append((100*(total-idle)/total if valid else None,100*sum(x['owner'] for x in ss)/total if split else None,100*sum(x['wifi'] for x in ss)/total if split else None))
    d={'n':len(rows),'pages':len(pages),'local_kib_s':len(pages)*4e6/sum(loc),'host_kib_s':len(pages)*4e6/sum(host),
       'jain':jain,'cp_nonidle':cp,'max_receipts':max((s.get('receipt_occupied',0)+s.get('receipt_staged',0) for s in snaps),default=0),
       'min_internal_free':min(s['imfree'] for s in snaps),'min_internal_lifetime':min(s['immin'] for s in snaps),'min_psram_free':min(s['psfree'] for s in snaps),
       'min_psram_lifetime':min(s['psmin'] for s in snaps),'min_internal_largest':min(s['imlarge'] for s in snaps),'min_psram_largest':min(s['pslarge'] for s in snaps),
       'host_stat_nudged':sum(s.get('host_stat_nudged',0) for s in snaps),'prep_moves':sum(len(r['prep']) for r in rows)}
    for prefix,xs in [('local',loc),('page',pages),('wall',host)]+[(k.removesuffix('_us'),v) for k,v in ops.items()]:
        for metric,val in zip(('mean_ms','p50_ms','p95_ms'),stats(xs)):d[f'{prefix}_{metric}']=val
    for k in METRICS:d[k]=c[k]
    return d
def fmt(x,digits=2):
    if x is None:return '-'
    return f'{x:.{digits}f}' if isinstance(x,float) else str(x)
def tr(xs):return '| '+' | '.join(xs)+' |'
def pair(a,b,k):return f'{fmt(a[k])}/{fmt(b[k])}'
def th(headers):return [tr(headers),tr(['---']*len(headers))]
def pct(a,b,k):
    return f'{(b[k]/a[k]-1)*100:+.1f}%' if a[k] else '-'
def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--root',type=Path,default=ROOT)
    parser.add_argument('--out',type=Path,default=Path(__file__).parent)
    args=parser.parse_args();args.out.mkdir(parents=True,exist_ok=True)
    arms=[];sections=[];excluded=[];final={}; traces=[]
    ownership=0
    for directory in DIRS:
        for path in sorted((args.root/directory).glob('*/summary.json')):
            # Never copy arbitrary JSON strings, identity fields, wire data,
            # exact state or error detail into the output.
            label=path.parent.name
            if not label.replace('-','').isalnum():continue
            try:s=json.loads(path.read_text(encoding='utf-8'))
            except (OSError,ValueError):excluded.append((label,'unreadable/in-progress checkpoint'));continue
            if 'cohorts' not in s:continue
            for case in s.get('trace_cases',[]):
                name=case.get('name'); variant=case.get('variant')
                if name not in s.get('completed',[]) or variant not in (0,1):continue
                end=[]
                for line in case.get('ends',[]):
                    m=re.fullmatch(r'ST END events=(\d+) overflow=(\d+)',line)
                    if not m:break
                    end.append((int(m.group(1)),int(m.group(2))))
                if len(end)==s['roster']:
                    traces.append((label,name,s['modes'][variant],len(end),sum(x[0] for x in end),sum(x[1] for x in end)))
            entries=[]
            for name,v in s['cohorts'].items():
                if name not in s.get('completed',[]):
                    why=f'not completed ({len(v.get("rows",[]))}/{2*s["batches"]} rows)'
                    if label=='screen-owner' and name=='bidi_mixed':why='discarded owner Bidi/SYNC failure: fixture global sequence crossed home, not an algorithm verdict; '+why
                    if label=='final-2node' and name=='fixed2':why='USB ClearCommError at pre-batch read-only STATP; no protocol verdict; fresh epoch re-run separately; '+why
                    excluded.append((label+'/'+name,why));continue
                try:rows,ab=rows_for(s,name)
                except (AssertionError,ValueError,KeyError,ZeroDivisionError,IndexError):
                    excluded.append((label+'/'+name,'validation or ownership boundary missing'));continue
                aa=[r for r in rows if r['variant']==0];bb=[r for r in rows if r['variant']==1]
                a,b=map(arm_metrics,(aa,bb));owner=2;ownership+=owner
                entry=(name,a,b,ab);entries.append(entry)
                for var,m,r,mtr in [(0,v['variants'][0],aa,a),(1,v['variants'][1],bb,b)]:
                    flat={k:val for k,val in mtr.items() if k!='cp_nonidle'}
                    for i,cpu in enumerate(mtr['cp_nonidle'],1):
                        for k,val in zip(('active_pct','owner_pct','wifi_pct'),cpu):flat[f'cpu{i}_{k}']=val
                    arms.append(dict(run=label,roster=s['roster'],workload=name,variant=var,mode=m,run_result=s['result'],readback_ms=s.get('readback_ms'),owner_checks=owner,
                      abba_block=ab[0],abba_wins=ab[1],abba_compared=ab[2],abba_tail=ab[3],abba_unmatched=ab[4],**flat))
                    if label.startswith(('final-3node','final-2node')):
                        final[(label,s['roster'],name,m)]=(mtr,role_profile(r),tuple(s.get('state',{}).get('identities',[])[:2]))
            if entries:sections.append((label,s['roster'],s['modes'],s['result'],entries))
    # Output explicit allowlisted values only, with no original session fields.
    md=['# QoS benchmark: complete validated cohorts','',
        'Each cell is baseline / candidate for the same run. n = measured batches per arm; pages = successful 4 KiB transfers. Local_max = max of target-device acquired_us within each batch, a lower bound on distributed wall time; its equivalent KiB/s is an upper-bound rate estimate, NOT RF throughput. Host wall is runner-observed batch time. P95 is nearest rank. Preparation transfers and trace probes are excluded. Counters before/after settling include maintenance + feedback, not MAC air-frame counts. SDK BUSY and MAC failures are separate; raw SDK submissions/air airtime are not available. Jain = equality of direction-specific local rates, not RF fairness. CPU = time-weighted snapshot intervals, including settle, not application-only CPU. RAM lifetime minima are cumulative across preceding arms, not isolated per-mode overhead. ABBA counts only complete role-matched blocks; unmatched and odd tails stay in full arm summaries but are omitted from block win comparison.','']
    for label,roster,modes,status,entries in sections:
        md += [f'## {label}: {roster} nodes, modes {modes[0]} / {modes[1]}, {status}', '']
        md+=th(['Workload','n/page A:B','Local mean ms','P50','P95','Page mean/P95 A:B','Local KiB/s','Host KiB/s','ABBA candidate wins (tail/unmatched)'])
        for n,a,b,ab in entries:
            md.append(tr([n,f'{a["n"]}/{b["n"]}; {a["pages"]}/{b["pages"]}',pair(a,b,'local_mean_ms'),pair(a,b,'local_p50_ms'),pair(a,b,'local_p95_ms'),
                          f'{fmt(a["page_mean_ms"])}/{fmt(a["page_p95_ms"])} : {fmt(b["page_mean_ms"])}/{fmt(b["page_p95_ms"])}',
                          pair(a,b,'local_kib_s'),pair(a,b,'host_kib_s'),f'{ab[1]}/{ab[2]} ({ab[3]}/{ab[4]})']))
        md+=['']+th(['Workload','WCP TX/RX A:B','Retries/long RTO A:B','MAC fail/SDK BUSY A:B','Receipt waits/wakes A:B','Drains/hits A:B','SIGNAL/LOCK/UNLOCK P95 A:B','Jain A:B','Owner boundaries'])
        for n,a,b,ab in entries:
            def duo(k,l):return f'{a[k]}/{a[l]} : {b[k]}/{b[l]}'
            sync=' : '.join('/'.join(fmt(x[f'{op}_p95_ms']) for op in ('signal','lock','unlock')) for x in (a,b))
            md.append(tr([n,duo('tx','rx'),duo('retries','rtobulk'),duo('macfail','sdkbusy'),duo('receipt_waits','receipt_wakes'),duo('receipt_drains','receipt_drain_hits'),sync,
                          f'{fmt(a["jain"],3)}/{fmt(b["jain"],3)}','2/2 matched & disjoint']))
        md+=['']+th(['Workload','CPU non-idle % per node A:B','Min internal/PSRAM free B A:B','Lifetime min internal/PSRAM B A:B','Peak observed receipt slots A:B','Readback nudges A:B'])
        for n,a,b,ab in entries:
            cpu=' : '.join('/'.join(fmt(t[0],1) for t in x['cp_nonidle']) for x in (a,b))
            md.append(tr([n,cpu,f'{a["min_internal_free"]}/{a["min_psram_free"]} : {b["min_internal_free"]}/{b["min_psram_free"]}',
                          f'{a["min_internal_lifetime"]}/{a["min_psram_lifetime"]} : {b["min_internal_lifetime"]}/{b["min_psram_lifetime"]}',
                          pair(a,b,'max_receipts'),pair(a,b,'host_stat_nudged')]))
        md+=['']
    md+=['## Final fixed-pair 2-node vs 3-node','Same mode, same measured roles and same physical pair identity (compared internally, not exported). The third node in the 2-node case did not participate. These are separate runs, not ABBA across rosters; differences may include environmental/run-order drift.','']
    md+=th(['Run 2 / run 3','Workload/mode','Mean ms 2/3 (%3 over2)','P95 ms 2/3','Host KiB/s 2/3','Local KiB/s 2/3','Comparable'])
    comparable=0
    runs2=sorted({label for label,z,n,m in final if z==2})
    runs3=sorted({label for label,z,n,m in final if z==3})
    for l2 in runs2:
        for l3 in runs3:
            for name in sorted(PAIRS):
                for mode in sorted({m for label,z,n,m in final if n==name}):
                    k2=(l2,2,name,mode);k3=(l3,3,name,mode)
                    if k2 not in final or k3 not in final:continue
                    a,ap,ai=final[k2];b,bp,bi=final[k3]
                    ok=ap==bp and len(ai)==len(bi)==2 and ai==bi
                    if not ok:
                        md.append(tr([f'{l2}/{l3}',f'{name}/{mode}','-','-','-','-','not matched; no comparison']));continue
                    comparable+=1
                    md.append(tr([f'{l2}/{l3}',f'{name}/{mode}',f'{pair(a,b,"local_mean_ms")} ({pct(a,b,"local_mean_ms")})',pair(a,b,'local_p95_ms'),pair(a,b,'host_kib_s'),pair(a,b,'local_kib_s'),'yes']))
    if not comparable:md.append(tr(['-','-','-','-','-','-','pending/unmatched']))
    md+=['','## Independent trace probes (never performance cohorts)','']
    md+=th(['Run','Workload','Mode','Dumps','Events','Overflow'])
    for trace in traces:md.append(tr([str(x) for x in trace]))
    md.append(tr(['TOTAL','-','-',str(sum(x[3] for x in traces)),str(sum(x[4] for x in traces)),str(sum(x[5] for x in traces))]))
    md+=['','## Excluded/incomplete (not aggregated)','']
    md += [f'- {n}: {why}' for n,why in excluded] or ['- None.']
    md += ['',f'Validated boundary snapshots across included cohorts: {ownership}. Distinct measured cohorts are never pooled into a common performance mean.']
    (args.out/'qos-summary.md').write_text('\n'.join(md)+'\n',encoding='utf-8')
    fields=list(dict.fromkeys(k for a in arms for k in a))
    with (args.out/'qos-cohorts.csv').open('w',encoding='utf-8',newline='') as f:
        w=csv.DictWriter(f,fieldnames=fields);w.writeheader();w.writerows(arms)
    print(f'{len(arms)} complete arm rows, {ownership} owner boundaries, {len(excluded)} excluded entries; {comparable} matched roster comparisons')
if __name__=='__main__':main()
