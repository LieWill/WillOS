#!/usr/bin/env python3
"""Read-only parse a complete serial run. Never extrapolate absent rows."""
import argparse,json,math,statistics,re
from pathlib import Path
def fields(line):return {k:int(v) for k,v in re.findall(r'(\w+)=(\d+)',line)}
def stat(values):
    s=sorted(values)
    return dict(n=len(s),mean=statistics.mean(s),p50=s[math.ceil(.5*len(s))-1],p95=s[math.ceil(.95*len(s))-1],max=s[-1])
def main():
    p=argparse.ArgumentParser();p.add_argument('log',type=Path);a=p.parse_args()
    text=a.log.read_text(encoding='utf-8',errors='replace')
    assert 'WCH FAIL' not in text and 'panic' not in text.lower() and 'WCH PASS rows=90' in text
    assert text.count('WCH BOUNDARY')==2
    branch=[fields(x) for x in text.splitlines() if x.startswith('WCH BRANCH ')]
    assert len(branch)==2 and [b['taken'] for b in branch]==[0,1] and all(b['hardware_faults']==1 for b in branch)
    assert branch[0]['result']==0xffffffff and branch[1]['result']==1047552
    rows=[fields(x) for x in text.splitlines() if x.startswith('WCH SAMPLE ')]
    scopes=[fields(x) for x in text.splitlines() if x.startswith('WCH SCOPE ')]
    assert len(rows)==90 and len(scopes)==30
    assert sorted(x['round'] for x in scopes)==list(range(30))
    assert all(all(x[k]==0 for k in ('hot_faults','mapping_hits','downloads','stores','erases')) for x in scopes)
    groups={}
    for mode in (0,1,2):
        rs=[x for x in rows if x['mode']==mode]
        assert len(rs)==30 and sorted(x['round'] for x in rs)==list(range(30))
        assert all(x['calls']==1000 and x['checksum']==43000 for x in rs)
        groups[str(mode)]={'total_us_batch':stat([x['total_us'] for x in rs]),
                          'per_call_us':stat([x['total_us']/1000 for x in rs]),
                          'cycles_per_call':stat([x['total_cycles']/1000 for x in rs])}
        if mode==2:
            groups[str(mode)].update(body_us_per_call=stat([x['body_us']/1000 for x in rs]),
                body_cycles_per_call=stat([x['body_cycles']/1000 for x in rs]),
                scope_residual_us=stat([x['residual_us'] for x in scopes]),
                scope_residual_cycles=stat([x['residual_cycles'] for x in scopes]),
                snapshots_us=stat([x['snapshot_us'] for x in scopes]))
    print(json.dumps(dict(modes=groups,branch=branch,boundary='outside/invalid/competitor PASS'),indent=2))
if __name__=='__main__':main()
