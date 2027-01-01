"""Offline short Trace. T3 uses SDK-returned (type,transaction,seq) with a successful
callback or a fully observed single-submit driver epoch. Never assume FIFO or equate T3 to peer RX.
Timestamps never compared between boards. The residual is a difference of elapsed intervals,
not a one-way RF estimate. Nonnegative check is NOT a clock synchronization procedure."""
from pathlib import Path
from collections import defaultdict
from statistics import mean,median
from math import ceil
import csv,json,re,sys
def q(xs,p):
 s=sorted(xs);return s[max(0,ceil(len(s)*p)-1)]
def stats(xs):
 if not xs:return dict(n=0)
 return dict(n=len(xs),mean=round(mean(xs),2),p50=q(xs,.5),p95=q(xs,.95),p99=q(xs,.99),max=max(xs))
def parse(p):
 lines=p.read_text(errors='replace').splitlines()
 rows=[tuple(map(int,s.split()[1:])) for s in lines if re.fullmatch(r'R \d+ \d+ \d+ \d+ \d+',s)]
 # Entire run <71min; isolate each pair of ARM/DUMP. No wrapped counter accepted.
 if rows:assert max(x[0] for x in rows)-min(x[0] for x in rows)<500_000_000
 widths={int(k):int(v) for k,v in [x.split()[1:] for x in lines if re.fullmatch(r'S \d+ \d+',x)]}
 ss=[dict((k,int(v)) for k,v in re.findall(r'(\w+)=(\d+)',s)) for s in lines if s.startswith('ST STATS')]
 assert len(ss)==2,(p,ss)
 delta={k:ss[1][k]-ss[0][k] for k in ss[0] if k!='txpend'}
 if rows:assert not int(re.search(r'ST END events=\d+ overflow=(\d+)',p.read_text()).group(1))
 return sorted(rows),widths,delta
def cb_map(rows):
 # At arm there may be outstanding frames: ignore until a callback reports drained pending=1.
 # For a wholly observed busy period of one submission and one callback, attribution is exact.
 done={};group=[];unknown=False
 for t,ev,typ,tid,a in rows:
  if ev==3:
   group.append((typ,tid,t));unknown|=len(group)>1
  elif ev==16:
   matches=[k for k,x in enumerate(group) if x[:2]==(typ,tid)]
   if matches:group.pop(matches[-1])
   else:unknown=True
  elif ev==4:
   if tid!=len(group):unknown=True
   if tid==1:
    if len(group)==1 and not unknown and a==0:done[group[0]]=t
    group=[];unknown=False
 return done
def main(d):
 d=Path(d);allrows=[];coh={};stages=defaultdict(lambda:defaultdict(list));detail=defaultdict(lambda:defaultdict(list));arrays={}
 for req in sorted(d.glob('*-t*-*.log')):
  if req.name.endswith('-'+PR+'.log'):continue
  name=req.name.rsplit('-',1)[0];cols=name.split('-');_,kind,gg,tt=cols[:4];g=int(gg[1:]);detail_on=int(tt[1:]);key='-'.join(cols[1:])
  r,sw,ds=parse(req);p,_,ps=parse(d/(name+'-'+PR+'.log'))
  assert sw and bool(detail_on)==bool(r) and bool(r)==bool(p)
  scope=coh.setdefault(key,{'sample_us':[],'dcount':defaultdict(int),'pcount':defaultdict(int),'cases':[]});scope['sample_us']+=list(sw.values());scope['cases'].append(name)
  for k,v in ds.items():scope['dcount'][k]+=v
  for k,v in ps.items():scope['pcount'][k]+=v
  if not detail_on:continue
  rmap=cb_map(r);pmap=cb_map(p)
  def payload_cb(records,mapping):
   for cb,ev,typ,tid,seq in records:
    if ev!=21:continue
    sub=[t for t,e,ty,tr,ss in records if e==3 and ty==typ and tr==tid and ss==seq and t<=cb]
    if len(sub)==1 and any(t==cb and e==4 and status==0 for t,e,_,_,status in records):
     key=(typ,tid,sub[0]); old=mapping.get(key)
     if old is not None:assert old==cb
     mapping[key]=cb
  payload_cb(r,rmap);payload_cb(p,pmap)
  rs,ans=(35,36) if kind=='F' else (19,20)
  def rows_by(rs,evt,typ=None,tid=None,lo=-1,hi=1<<62):
   return [z for z in rs if z[1]==evt and (typ is None or z[2]==typ) and(tid is None or z[3]==tid) and lo<=z[0]<=hi]
  def only(one):assert len(one)==1,one;return one[0][0]
  def first(one):assert one;return one[0][0]
  for app,total in sw.items():
   t0=only(rows_by(r,1,rs,app));t9=only(rows_by(r,8,0,app));owner=only(rows_by(r,14,0,app,t0,t9));finished=only(rows_by(r,15,0,app,t0,t9))
   qs=rows_by(r,2,rs,None,t0,t9);assert len(qs)==1,qs
   t1,_,_,tid,ticket=qs[0];rq=rows_by(r,3,rs,tid,t1,t9);t2=first(rq)
   # Source and target clocks are not aligned; never subtract a raw timestamp across these columns.
   t4=first(rows_by(p,5,rs,tid));t5=first(rows_by(p,6,rs,tid));t6=first(rows_by(p,7,rs,tid))
   t7=first(rows_by(p,2,ans,tid,t6));t7send=first(rows_by(p,3,ans,tid,t7));t8=first(rows_by(r,5,ans,tid,t2,t9));rd=first(rows_by(r,6,ans,tid,t8,t9))
   t3=rmap.get((rs,tid,t2));p3=pmap.get((ans,tid,t7send))
   assert total==t9-t0 and t0<=owner<=t1<=t2<=t8<=rd<=finished<=t9 and t4<=t5<=t6<=t7<=t7send,(name,app)
   rr=dict(case=name,sample=app,transaction=tid,ticket=ticket,T0_A=t0,T1_A=t1,T2_A=t2,T3_A=t3,T4_B=t4,T5_B=t5,T6_B=t6,T7_B=t7,T7send_B=t7send,T8_A=t8,T9_A=t9,resp_dispatch_A=rd,finish_A=finished,req_owner_A=owner,response_cb_B=p3)
   allrows.append(rr);vs=dict(end_to_end=t9-t0,app_to_wcp=t1-t0,app_post_owner=owner-t0,owner_to_wcp=t1-owner,req_wcp_to_driver=t2-t1,rxcb_to_dispatch=t5-t4,dispatch_to_biz_done=t6-t5,biz_to_response_q=t7-t6,response_q_to_driver=t7send-t7,peer_turnaround=t7send-t4,requester_rtt=t8-t2,residual_two_directions=(t8-t2)-(t7send-t4),resp_rxcb_to_dispatch=rd-t8,resp_dispatch_to_done=finished-rd,done_to_resume=t9-finished,response_to_app=t9-t8)
   # Cross-node duration residual only when there is one transmission in each
   # direction throughout the observation. No invented pairing after a retry.
   if len(rq)!=1 or len(rows_by(p,3,ans,tid))!=1 or len(rows_by(r,12,rs,tid)) or len(rows_by(p,12,ans,tid)):
    del vs['residual_two_directions']
   a10=rows_by(r,19,0,app);begin=rows_by(r,22,0,app)
   if a10:
    vs['t0_to_bounded_action']=a10[0][0]-t0
    if begin:vs['begin_to_bounded_action']=a10[0][0]-begin[0][0]
   if t3 is not None:vs['submit_to_mac_cb_exact']=t3-t2
   if p3 is not None:vs['response_submit_to_mac_cb_exact']=p3-t7send
   for ev,records,typ,field in [(9,r,rs,'req_seal'),(10,p,rs,'req_verify'),(9,p,ans,'response_seal'),(10,r,ans,'response_verify')]:
    vv=rows_by(records,ev,typ,tid)
    if vv:vs[field]=vv[0][4]
   if kind=='E':
    links=rows_by(r,17,ans,tid)
    for code,label in ((1,'confirmed_ticket'),(2,'ticket_already_done'),(0,'ticket_refused')):
     detail[key][label].append(sum(z[4]==code for z in links))
   for k,v in vs.items():stages[key][k].append(v)
   for label,records,typ in [('request',r,rs),('response',p,ans)]:
    # Credit refusals can repeat until the driver returns a slot.
    # For each tx record distinct refusal -> next successful lowering of this
    # transaction. Includes work until WCP schedules it, not just SDK wait.
    denied_at=None;span=0;closed=0
    for t,e,ty,tr,a in records:
     if (ty,tr)!=(typ,tid):continue
     if e==11 and denied_at is None:denied_at=t
     if e==3 and denied_at is not None:
      span+=t-denied_at;closed+=1;denied_at=None
    if denied_at is None:stages[key][label+'_credit_refusal_to_resubmit'].append(span)
    elif closed:detail[key][label+'_credit_censored'].append(1)
    for ev,field in [(11,'preflight_denial'),(12,'retry'),(3,'data_submits')]:
     zs=rows_by(records,ev,typ,tid)
     detail[key][label+'_'+field].append(len(zs))
     if ev==12:detail[key][label+'_timeout_retries'].append(sum(z[4]==0 for z in zs))
  begins=sorted(e[0] for e in r if e[1]==1)
  for aa,bb in zip(begins,begins[1:]): stages[key]['application_start_interval'].append(bb-aa)
  for label,records in [('A',r),('B',p)]:
   ticks=[e[0] for e in records if e[1]==13]
   for a,b in zip(ticks,ticks[1:]):stages[key]['owner_gap_'+label].append(b-a)
 # All percentiles are actual observed nearest-rank, stage percentiles are not additive.
 out={k:{'app_us':stats(v['sample_us']),'requester_delta':v['dcount'],'provider_delta':v['pcount'],'cases':v['cases'],'stages_us':{n:stats(xs) for n,xs in stages[k].items()},'counts':{n:dict(total=sum(xs),affected=sum(bool(i) for i in xs),n=len(xs)) for n,xs in detail[k].items()}} for k,v in coh.items()}
 (d/'summary.json').write_text(json.dumps(out,indent=2))
 with (d/'transactions.csv').open('w',newline='') as f:
  w=csv.DictWriter(f,fieldnames=allrows[0] if allrows else []);w.writeheader();w.writerows(allrows)
 for k,v in out.items():
  print(k,v['app_us'], 'exactT3',v['stages_us'].get('submit_to_mac_cb_exact',{}).get('n',0))
if __name__=='__main__':
 PR=sys.argv[2];main(sys.argv[1])
