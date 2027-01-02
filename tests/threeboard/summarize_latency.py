from pathlib import Path
import argparse, collections, csv, json, math, statistics, itertools
from collections import Counter
ROOT=Path('.')  # --root: explicit directory containing the run folders
PAIRS={'fixed','fixed2','fixed_mixed','bidi','bidi_mixed'}
COUNTERS=('tx','rx','txbytes','rxbytes','retries','rto1','rtobulk','fast','fragt','acks','windows','busy','sdkbusy','macfail','auth','drop','acquired','data_tx','published','taken','queries','frozen_retries','receipt_waits','receipt_wakes','receipt_drains','receipt_drain_hits','receipt_reacquire_proofs','taken_sup','taken_conf','p2p_taken_tx','p2p_taken_rx','qos_short_boosts','qos_peer_switches','qos_fresh_deferred','headroom_enter','headroom_leave','headroom_refused','action_runs','action_pressure_yields','bundle','bundleitx')
OPS=('signal_us','lock_us','unlock_us')
STAGES=('app_queue_us','queue_submit_us','submit_first_rx_us','first_rx_publish_us','publish_callback_us')
def stat(xs,scale=1000):
    if not xs:return dict(n=0,mean=None,p50=None,p95=None,p99=None,max=None)
    s=sorted(xs)
    return dict(n=len(s),mean=statistics.mean(s)/scale,p50=s[math.ceil(.5*len(s))-1]/scale,
                p95=s[math.ceil(.95*len(s))-1]/scale,p99=s[math.ceil(.99*len(s))-1]/scale,max=s[-1]/scale)
def local(r):return max(f['batch']['acquired_us'] for f in r['flows'])
def schedule(n,b):
    chunks=[];left=n
    while left:
        k=min(b,left//2)
        if k:chunks.append(([0]*k+[1]*k+[1]*k+[0]*k,True));left-=2*k
        else:chunks.append(([0,1],False));left-=1
    return chunks
def role_profile(rows):
    return Counter((r['role'],tuple(sorted((f['node'],tuple(f['sources']),f['mix'],f['syncpeer'],len(f['pages'])) for f in r['flows']))) for r in rows)
def blocks(rows,n,role_mod):
    order=[r['variant'] for r in rows]
    opts=[b for b in range(1,n+1) if [v for p,_ in schedule(n,b) for v in p]==order]
    assert opts,'not exact ABBA order'
    b=opts[0];wins=compared=tail=unmatched=0;cursor=0
    for seq,abba in schedule(n,b):
        seg=rows[cursor:cursor+len(seq)];cursor+=len(seq)
        if not abba:tail+=1;continue
        a=[r for r in seg if r['variant']==0];c=[r for r in seg if r['variant']==1]
        if role_profile(a)!=role_profile(c):unmatched+=1;continue
        compared+=1;wins+=statistics.mean(map(local,c))<statistics.mean(map(local,a))
    for var in (0,1):assert [r['role'] for r in rows if r['variant']==var]==[i%role_mod for i in range(n)]
    return dict(block=b,wins=wins,compared=compared,odd_tail=tail,unmatched=unmatched)
def validate_rows(rows,name,modes,roster):
    for r in rows:
        assert r['variant'] in (0,1) and r['mode']==modes[r['variant']] and r['workload']==name and len(r['delta'])==roster
        assert len(r['before'])==len(r['after'])==roster and r['host_wall_us']>0
        expected=Counter()
        for f in r['flows']:
            b=f['batch']
            assert b['errors']==0 and len(f['pages'])==len(f['sources'])==b['width'] and f['node']==b['node']-1
            assert all(p['rc']==0 and p['elapsed_us']==p['end_us']-p['start_us']>=0 for p in f['pages'])
            expected[f['node']]+=len(f['pages'])
        assert all(d['published']==expected[i] and d['auth']==0 and all(x>=0 for x in d.values()) for i,d in enumerate(r['delta']))
        assert all(st['mode']==r['mode'] for st in r['before']+r['after'])
def compare_ready(s,name):
    v=s['cohorts'][name];rows=v['rows'];n=s['batches'];roster=s['roster'];modes=v['variants']
    assert name in s['completed'] and 'aggregate' in v and len(rows)==2*n
    assert Counter(r['variant'] for r in rows)==Counter({0:n,1:n})
    checks=[c for c in s.get('owner_checks',[]) if c['cohort']==name]
    assert Counter(c['boundary'] for c in checks)==Counter({'before':1,'after':1})
    for c in checks:
        masks=c['actual'];assert masks==c['expected'] and len(masks)==roster and sum(x.bit_count() for x in masks)==6
        assert all(not masks[i]&masks[j] for i in range(roster) for j in range(i+1,roster))
    validate_rows(rows,name,modes,roster)
    return rows,blocks(rows,n,2 if name in PAIRS else 3)
def metrics(rows):
    pp=[];flow=collections.defaultdict(list);ops={k:[] for k in OPS};host=[];loc=[];c=Counter()
    for r in rows:
        loc.append(local(r));host.append(r['host_wall_us'])
        for f in r['flows']:
            for src,p in zip(f['sources'],f['pages']):
                x=p['elapsed_us'];pp.append(x);flow[(src,f['node'])].append(x)
            if f['mix']:
                for k in OPS:ops[k].append(f['batch'][k])
        for dd in r['delta']:c.update(dd)
    rates={f'{src+1}->{dst+1}':len(xs)*4e6/sum(xs) for (src,dst),xs in flow.items() if sum(xs)>0}
    rr=list(rates.values());jain=sum(rr)**2/(len(rr)*sum(x*x for x in rr)) if rr else None
    snaps=[st for row in rows for st in row['before']+row['after']]
    cp=[]
    for i in range(len(rows[0]['cpu'])):
        ss=[r['cpu'][i] for r in rows]
        valid=all(x['valid'] and 0<=x['idle']<=x['total'] and x['total']>0 for x in ss)
        total=sum(x['total'] for x in ss);idle=sum(x['idle'] for x in ss)
        split=valid and all(0<=x['owner']<=x['total']-x['idle'] and 0<=x['wifi']<=x['total']-x['idle'] and x['owner']+x['wifi']<=x['total']-x['idle'] for x in ss)
        cp.append(dict(node=i+1,nonidle_pct=100*(total-idle)/total if valid else None,
            owner_pct=100*sum(x['owner'] for x in ss)/total if split else None,wifi_pct=100*sum(x['wifi'] for x in ss)/total if split else None))
    d=dict(n=len(rows),pages=len(pp),local_kib_s=len(pp)*4e6/sum(loc),host_kib_s=len(pp)*4e6/sum(host),
           jain=jain,peer_local_rate_kib_s=rates,peer_page_stats_ms={f'{src+1}->{dst+1}':stat(xs) for (src,dst),xs in flow.items()},
           cpu=cp,receipt_peak=max(s.get('receipt_occupied',0)+s.get('receipt_staged',0) for s in snaps),
           receipt_occupied_peak=max(s.get('receipt_occupied',0) for s in snaps),receipt_staged_peak=max(s.get('receipt_staged',0) for s in snaps),
           imfree_min=min(s['imfree'] for s in snaps),immin_lifetime_min=min(s['immin'] for s in snaps),
           psfree_min=min(s['psfree'] for s in snaps),psmin_lifetime_min=min(s['psmin'] for s in snaps),
           imlargest_min=min(s['imlarge'] for s in snaps),pslargest_min=min(s['pslarge'] for s in snaps),
           host_stat_nudged=sum(s.get('host_stat_nudged',0) for s in snaps),prep_moves=sum(len(r['prep']) for r in rows))
    for prefix,xs in [('local',loc),('page',pp),('host',host)]+[(k.removesuffix('_us'),v) for k,v in ops.items()]:
        q=stat(xs);d[f'{prefix}_n']=q['n']
        for k,val in q.items():
            if k!='n':d[f'{prefix}_{k}_ms']=val
    for k in COUNTERS:d[k]=c[k]
    return d
def trace_summary(label,s):
    out=[]
    for t in s.get('trace_cases',[]):
        name=t.get('name');v=t.get('variant')
        if name not in s.get('completed',[]) or v not in (0,1):continue
        trs=t.get('traces',[])
        if len(trs)!=s['roster']:continue
        valid=bool(t.get('valid')) and all(z.get('valid') and not z.get('malformed',0) for z in trs)
        e={key:sum(z['ends'].get(key,{}).get('events',0) for z in trs) for key in ('ST END','ST FLOW_END')}
        overflow=sum(z['ends'].get(key,{}).get('overflow',0) for z in trs for key in ('ST END','ST FLOW_END'))
        vals={k:[] for k in STAGES+('request_hmac_us','transfer_hmac_us','rx_dispatch_us')}
        if valid:
            for item in t.get('stages',[]):
                for k in STAGES:
                    x=item.get(k)
                    if isinstance(x,(int,float)) and x>=0:vals[k].append(x)
                for k in ('request_hmac_us','transfer_hmac_us'):
                    vals[k].extend(x for x in item.get(k,[]) if isinstance(x,int) and x>=0)
                rx=item.get('transfer_rx_us',[]);ds=item.get('transfer_dispatch_us',[])
                # Pair only fully matching ordered samples; no cross-device subtraction.
                if len(rx)==len(ds):
                    vals['rx_dispatch_us'].extend(b-a for a,b in zip(rx,ds) if b>=a)
        out.append(dict(run=label,workload=name,mode=s['modes'][v],valid=valid,dumps=len(trs),
             short_events=e['ST END'],flow_events=e['ST FLOW_END'],overflow=overflow,
             traced_pages=len(t.get('stages',[])) if valid else 0,stage_us={k:stat(a,1) for k,a in vals.items()}))
    return out
def write_csv(path,rows):
    flat=[]
    for r in rows:
        d={k:v for k,v in r.items() if not isinstance(v,(dict,list))}
        for x in ('abba','peer_local_rate_kib_s','peer_page_stats_ms'):
            if x in r:d[x]=json.dumps(r[x],separators=(',',':'))
        for cpu in r.get('cpu',[]):
            for k in ('nonidle_pct','owner_pct','wifi_pct'):d[f'cpu{cpu["node"]}_{k}']=cpu[k]
        flat.append(d)
    fields=list(dict.fromkeys(k for d in flat for k in d))
    with path.open('w',encoding='utf-8',newline='') as f:
        w=csv.DictWriter(f,fieldnames=fields);w.writeheader();w.writerows(flat)
def main():
    par=argparse.ArgumentParser()
    par.add_argument('--root',type=Path,default=ROOT);par.add_argument('--out',type=Path,default=Path(__file__).parent)
    arg=par.parse_args();arg.out.mkdir(parents=True,exist_ok=True)
    arms=[];warm=[];trace=[];excluded=[];runs=[];final={}
    for p in sorted(arg.root.glob('*/summary.json')):
        label=p.parent.name
        if not label.replace('-','').isalnum():continue
        if not (label in {'smoke','iter1','iter2','iter2-fresh','iter3','steady-trace'} or label.startswith(('final-3node','final-2node'))):continue
        try:s=json.loads(p.read_text(encoding='utf-8'))
        except (OSError,ValueError):excluded.append(dict(run=label,reason='unreadable/in-progress checkpoint'));continue
        if 'cohorts' not in s:continue
        runs.append(dict(run=label,result=s.get('result'),modes=s.get('modes'),roster=s.get('roster'),batches=s.get('batches'),completed=list(s.get('completed',[]))))
        if not s['cohorts'] and s.get('result')=='FAIL':
            excluded.append(dict(run=label,workload=None,reason='failed resume before business; 0 measured rows' if label=='iter2' else 'failed before completed checkpoint',rows=0));continue
        if label=='steady-trace':
            # This separate experiment is a traced probe set, not a formal
            # performance cohort. Preserve its warm operations in their own
            # epochs and only count verified trace cases.
            checks=s.get('owner_checks',[])
            ok=Counter(x['boundary'] for x in checks)==Counter({'before':1,'after':1})
            if ok:
                for x in checks:
                    masks=x['actual']
                    ok &= masks==x['expected'] and len(masks)==s['roster'] and sum(v.bit_count() for v in masks)==6
                    ok &= all(not masks[i]&masks[j] for i in range(len(masks)) for j in range(i+1,len(masks)))
            if not ok:
                excluded.append(dict(run=label,reason='steady trace owner boundaries missing/invalid'));continue
            wr=s.get('warm_rows',[]);wc=s.get('warm_batches',0)
            if wr and wc:
                for j,start in enumerate(range(0,len(wr),wc)):
                    group=wr[start:start+wc];v=group[0]['variant']
                    assert len(group)==wc and all(r['variant']==v for r in group)
                    validate_rows(group,'single',s['modes'],s['roster'])
                    warm.append(dict(run=label,workload='single',roster=s['roster'],run_result=s['result'],readback_ms=s.get('readback_ms'),epoch_index=j+1,mode=s['modes'][v],variant=v,**metrics(group)))
            trace.extend(trace_summary(label,s))
            continue
        for name,v in s['cohorts'].items():
            if name not in s.get('completed',[]):
                why='incomplete; no performance verdict'
                if label=='final-3node' and name=='fixed2' and s.get('result')=='FAIL':why='one board USB pre-BENCH read-only STATP/SESSION write timeout; no protocol verdict'
                excluded.append(dict(run=label,workload=name,reason=why,rows=len(v.get('rows',[])),expected=2*s['batches']));continue
            try:rows,ab=compare_ready(s,name)
            except (AssertionError,KeyError,ValueError,ZeroDivisionError):
                excluded.append(dict(run=label,workload=name,reason='ownership/ABBA/sample validation failed'));continue
            meta=dict(run=label,workload=name,roster=s['roster'],run_result=s['result'],readback_ms=s.get('readback_ms'))
            for var in (0,1):
                a=[r for r in rows if r['variant']==var];mode=v['variants'][var]
                item=dict(**meta,variant=var,mode=mode,owner_checks=2,abba=ab,**metrics(a))
                arms.append(item)
                if label.startswith(('final-3node','final-2node')):
                    final[(label,s['roster'],name,mode)]=(item,role_profile(a),tuple(s.get('state',{}).get('identities',[])[:2]))
            wr=v.get('warm_rows',[]);wcount=v.get('warm_batches_each_epoch',0)
            if wr:
                try:
                    assert wcount>0
                    expected=[k for k,g in itertools.groupby(r['variant'] for r in rows)]
                    assert len(wr)==wcount*len(expected)
                    epoch_rows=[]
                    for j,var in enumerate(expected):
                        group=wr[j*wcount:(j+1)*wcount]
                        assert [r['variant'] for r in group]==[var]*wcount
                        # Warm rotation begins with the then-current owner,
                        # not necessarily logical node zero after ABBA switches.
                        first=group[0]['role']
                        assert first in range(3) and [r['role'] for r in group]==[(first+i)%3 for i in range(wcount)]
                        validate_rows(group,name,v['variants'],s['roster'])
                        epoch_rows.append(dict(**meta,epoch_index=j+1,variant=var,mode=v['variants'][var],**metrics(group)))
                    warm.extend(epoch_rows)
                except (AssertionError,KeyError,ValueError,ZeroDivisionError):
                    excluded.append(dict(run=label,workload=name,reason='warm row validation incomplete; never included in measured arms'))
        trace.extend(trace_summary(label,s))
    fair=[]
    for l2 in sorted({r for r,z,n,m in final if z==2}):
        for l3 in sorted({r for r,z,n,m in final if z==3}):
            for name in sorted(PAIRS):
                for mode in sorted({m for r,z,n,m in final if n==name}):
                    k2=(l2,2,name,mode);k3=(l3,3,name,mode)
                    if k2 not in final or k3 not in final:continue
                    a,ap,ai=final[k2];b,bp,bi=final[k3]
                    comparable=ap==bp and ai==bi and len(ai)==2
                    result=dict(run2=l2,run3=l3,workload=name,mode=mode,matched=comparable)
                    if comparable:
                        for k in ('local_mean_ms','local_p95_ms','local_p99_ms','host_kib_s','local_kib_s','jain'):
                            result[k]=[a[k],b[k]]
                    fair.append(result)
    summary=dict(note='local max is a lower-bound wall duration, equivalent throughput is not physical RF throughput; same-MCU stage durations only; WCP counters include maintenance/feedback; CPU is time-weighted over snapshots, RAM lifetime minima cumulative; warm/trace/prep excluded from measured arms; Jain is equality of per-direction local rates; P99 nearest rank is second-largest at n=100 and maximum at n=30',
                 runs=runs,measured_arms=arms,warm_epochs=warm,trace_cases=trace,fixed_pair_comparison=fair,excluded=excluded)
    steady=arg.root/'steady-trace'/'summary.json'
    if steady.exists() and any(t['run']=='steady-trace' and t['valid'] for t in trace):
        try:
            raw=json.loads(steady.read_text(encoding='utf-8'))
            grouped={}
            for t in raw.get('trace_cases',[]):
                if not t.get('valid'):continue
                mode=raw['modes'][t['variant']]
                d=grouped.setdefault(mode,{'probes':0,'local_us':[],'stage_us':{k:[] for k in STAGES}})
                d['probes']+=1;d['local_us'].append(local(t['row']))
                for st in t.get('stages',[]):
                    for k in STAGES:
                        if isinstance(st.get(k),(int,float)) and st[k]>=0:d['stage_us'][k].append(st[k])
            summary['steady_trace_groups']={str(mode):dict(probes=d['probes'],local_ms=stat(d['local_us']),stage_us={k:stat(v,1) for k,v in d['stage_us'].items()}) for mode,d in grouped.items()}
        except (ValueError,KeyError,AssertionError):pass
    summary['totals']=dict(arms=len(arms),batches=sum(a['n'] for a in arms),pages=sum(a['pages'] for a in arms),
                         validated_owner_boundaries=len(arms),warm_epochs=len(warm),warm_batches=sum(a['n'] for a in warm),
                         trace_dumps=sum(a['dumps'] for a in trace),trace_short=sum(a['short_events'] for a in trace),
                         trace_flow=sum(a['flow_events'] for a in trace),trace_overflow=sum(a['overflow'] for a in trace))
    for k in COUNTERS:summary['totals'][k]=sum(a[k] for a in arms)
    (arg.out/'latency-summary.json').write_text(json.dumps(summary,ensure_ascii=True,indent=1)+'\n',encoding='utf-8')
    write_csv(arg.out/'latency-cohorts.csv',arms);write_csv(arg.out/'latency-warm.csv',warm)
    print(json.dumps(summary['totals'],separators=(',',':')))
if __name__=='__main__':main()
