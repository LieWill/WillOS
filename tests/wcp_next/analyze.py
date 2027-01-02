#!/usr/bin/env python3
"""Pool equal-mode raw samples, not medians of medians. Read-only."""
import argparse, json, math, statistics
from collections import defaultdict
from pathlib import Path
def stats(values):
    v=sorted(values)
    if not v:return {'n':0}
    pct=lambda p:v[max(0,math.ceil(p*len(v))-1)]
    return {'n':len(v),'mean_ms':round(statistics.mean(v)/1000,3),'p50_ms':round(pct(.50)/1000,3),'p95_ms':round(pct(.95)/1000,3),'max_ms':round(v[-1]/1000,3)}
def main():
    p=argparse.ArgumentParser()
    p.add_argument('summaries',nargs='+',type=Path)
    a=p.parse_args()
    result=[]
    keys=('tx','rx','txbytes','retries','rto1','rtobulk','data_tx','queries','acquired','taken','acquire_sup','acquire_conf','taken_sup','taken_conf','auth','drop','macfail','fragt','switches','muxctl','muxtail','muxrx','muxitx','muxirx')
    for f in a.summaries:
        groups=defaultdict(list)
        for row in json.loads(f.read_text()):
            groups[(row['mode'],row['width'],row['mix'],row.get('simultaneous_directions',False))].append(row)
        for (mode,width,mix,duplex),rows in sorted(groups.items()):
            samples=[s for row in rows for s in row['samples']]
            allpages=[p for s in samples for p in s['pages']]
            count=len(samples)*width
            for s in samples:
                assert s['batch']['width']==width and s['batch']['errors']==0
            d={k:sum(v[k] for row in rows for v in row['deltas']) for k in keys if all(k in v for row in rows for v in row['deltas'])}
            result.append(dict(source=str(f),mode=mode,width=width,mix=mix,duplex=duplex,cohorts=len(rows),acquisitions=count,
                               byte_checks=count*4096,missing_detail=count-len(allpages),
                               batch=stats([s['batch']['acquired_us'] for s in samples]),
                               page_from_batch=stats([v['end_us'] for v in allpages]),
                               page_after_submission=stats([v['elapsed_us'] for v in allpages]),
                               signal=stats([s['batch']['signal_us'] for s in samples]) if mix else {'n':0},
                               lock=stats([s['batch']['lock_us'] for s in samples]) if mix==2 else {'n':0},
                               unlock=stats([s['batch']['unlock_us'] for s in samples]) if mix==2 else {'n':0},
                               direction={str(i):stats([s['batch']['acquired_us'] for s in samples if s['batch']['node']==i]) for i in (1,2)},
                               counters=d,tx_per_acquisition=round(d['tx']/count,3),
                               endpoint_throughput_kib_s=round(count*4096*1e6/(1024*sum(s['batch']['acquired_us'] for s in samples)),3),
                               retry_events_per_100_tx=round(100*d['retries']/d['tx'],3) if d.get('tx') else None,
                               heap_snapshots={k:{'min':min(v[k] for row in rows for v in row['after']),'max':max(v[k] for row in rows for v in row['after'])}
                                for k in ('rpeak','peerpeak','imfree','immin','imlarge','psfree','psmin','pslarge') if all(k in v for row in rows for v in row['after'])}))
    print(json.dumps(result,ensure_ascii=False,indent=2))
if __name__=='__main__':main()
