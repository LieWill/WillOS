"""Aggregate actual dsync latency; never subtract absolute MCU clocks."""
from pathlib import Path
import argparse,json,re,math,statistics as st
if not __debug__:
 raise SystemExit("Do not disable validation assertions")
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument("out",type=Path,help="private evidence directory")
parser.add_argument("--home-log",type=Path,required=True,help="home/node1 log, relative to out or absolute")
parser.add_argument("--client-log",type=Path,required=True,help="client/node2 log, relative to out or absolute")
parser.add_argument("--short",action="store_true")
args=parser.parse_args()
d=args.out;short=args.short
home_path=d/args.home_log;client_path=d/args.client_log
if home_path.resolve()==client_path.resolve():
 parser.error("home and client logs must differ")
p=client_path.read_text(errors="replace").splitlines()
h=home_path.read_text(errors="replace").splitlines()
rows=[tuple(map(int,x.split()[1:])) for x in p if re.fullmatch(r'X \d+ \d+ \d+ \d+ \d+',x)]
client=[tuple(map(int,x.split()[1:])) for x in p if re.fullmatch(r'R \d+ \d+ \d+ \d+ \d+ \d+',x)]
home=[tuple(map(int,x.split()[1:])) for x in h if re.fullmatch(r'R \d+ \d+ \d+ \d+ \d+ \d+',x)]
assert len(rows)==768 and len(client)==768, (len(rows),len(client),len(home))
def stats(seq):
 s=sorted(seq);q=lambda z:s[math.ceil(len(s)*z)-1]
 return dict(n=len(s),mean=round(st.mean(s),2),p50=q(.5),p95=q(.95),p99=q(.99),max=s[-1])
result={}
for tag,phase,seq,us,end in rows:
 obj=4 if tag<200 else 3;mode=(0,1,1,0)[tag%100];operation='signal' if obj==4 else ('lock','unlock')[phase]
 status={'signal':2,'lock':3,'unlock':4}[operation]
 c=[x for x in client if x[:5]==(obj,0,seq,status,2)]
 cm=[x[-1] for x in home if x[:5]==(obj,0,seq,status,1)]
 assert len(c)==1 and cm and end>=c[0][-1],(tag,phase,seq,c,cm)
 resume=end-c[0][-1]
 assert resume<=us+8,(resume,us)
 key=f'{operation}-'+(f'ack{mode}' if short else f'prio{6 if mode else 2}')
 q=result.setdefault(key, {'end_to_end_us':[],'callback_to_bounded_action_us':[],'pre_callback_estimate_us':[],'same_identity_home_emits':[]})
 q['end_to_end_us'].append(us);q['callback_to_bounded_action_us'].append(resume)
 q['pre_callback_estimate_us'].append(max(0,us-resume));q['same_identity_home_emits'].append(len(cm))
out={k:{k2:stats(v2) for k2,v2 in v.items()} for k,v in result.items()}
assert all(v['end_to_end_us']['n']==128 for v in out.values())
if short:
 by={}
 for role,lines in [('home',h),('client',p)]:
  for row in lines:
   if not row.startswith('ST STAT '):continue
   bits=row.split();tag=int(bits[2])
   by.setdefault((role,tag),[]).append({k:int(v) for k,v in (field.split('=') for field in bits[3:])})
 for key in out:
  op,mode=key.split('-');obj=4 if op=='signal' else 3
  tags=[(100 if obj==4 else 200)+i for i,m in enumerate((0,1,1,0)) if mode==f'ack{m}']
  out[key]['cohort_shared_stats']={}
  for role in ('home','client'):
   sums={}
   for tag in tags:
    pair=by[role,tag];assert len(pair)==2
    for k in pair[0]:sums[k]=sums.get(k,0)+pair[1][k]-pair[0][k]
   out[key]['cohort_shared_stats'][role]=sums
(d/'benchmark-summary.json').write_text(json.dumps(out,indent=2))
print(json.dumps(out,ensure_ascii=False))
