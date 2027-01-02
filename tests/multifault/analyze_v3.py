from pathlib import Path
from collections import Counter,defaultdict
import csv,json,statistics as st,math,sys
D=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else Path.cwd()
FORMAL=D/'attempt2/formal/summary.json'
SMOKE=D/'attempt2/smoke/summary.json'
NAMES={'v3_bidi_off':'双向四页：OFF→NEW','v3_bidi':'双向四页：v2 JOINT→NEW','v3_wake':'单向双页：仅早唤醒','v3_single_off':'单页：OFF→NEW','v3_single':'单页：v2 JOINT→NEW','v3_dual':'单向双页：v2 JOINT→NEW','v3_mixed':'双页SIGNAL/LOCK：v2 JOINT→NEW','v3_bidi_gate':'双向：仅Adaptive2→BIDI3','v3_fast':'单页：仅单票快路','v3_feedback':'双向：仅长RTO下限40ms'}
def load(p):
 return json.loads(p.read_text(encoding='utf8'))
def fmt(x,d=3):return f'{x:.{d}f}'
def ms(x):return fmt(x/1000)
def pct(a,b):return f'{(b/a-1)*100:+.1f}%' if a else '—'
def dist(x):
 if not x:return None
 return dict(n=len(x),mean=st.mean(x),p50=st.median(x),p95=sorted(x)[max(0,math.ceil(len(x)*.95)-1)],max=max(x))
def dur(a,b):
 x=(b-a)&0xffffffff
 return x if x<2**31 else None
def desc(x):
 q=dist(x)
 return '—' if not q else f'n={q["n"]},P50={q["p50"]:.1f},P95={q["p95"]},max={q["max"]}µs'
def block_ratios(g):
 out=[]
 for i in range(0,200,40):
  seg=g['rows'][i:i+40]
  assert Counter(r['variant'] for r in seg)=={0:20,1:20}
  a,b=[st.mean(max(c['case']['us'] for c in r['cases']) for r in seg if r['variant']==v)for v in (0,1)]
  out.append(b/a)
 return out
def complete_groups(z):
 return {k:g for k,g in z['cohorts'].items() if len(g['rows'])==200 and all(g.get('aggregate',{}).get(str(i),{}).get('n')==100 for i in (0,1))}
def report(z):
 groups=complete_groups(z)
 o=['每臂严格100批，共200批/组，ABBA A10/B20/A10重复5块、两方向每臂50。下表“整批”指同一MCU任务scope时间，双向取两板各自本地scope较大值（不直接相减跨板时钟）；以4KiB×完成页数/累计该时间计算局部等效吞吐，另保留主机观测墙钟。确认所有范围、profile和host_pacing一致；业务前后STAT区间WCP提交包含必要后台控制，非实际PHY空口帧。','=','|实验（A→B）|完成（A+B）|均值 ms|P50 ms|P95 ms|KiB/s|WCP帧|软件重传|','|---|---:|---:|---:|---:|---:|---:|---:|']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)] for i in (0,1));x,y=a['scope_local_max'],b['scope_local_max']; t,u=(v['local_duration_pages_per_s']*4 for v in (a,b))
  o.append(f"|{NAMES[k]}|100+100|{ms(x['mean_us'])}→{ms(y['mean_us'])} ({pct(x['mean_us'],y['mean_us'])})|{ms(x['p50_us'])}→{ms(y['p50_us'])}|{ms(x['p95_us'])}→{ms(y['p95_us'])} ({pct(x['p95_us'],y['p95_us'])})|{t:.2f}→{u:.2f}|{a['frames']}→{b['frames']}|{a['retries']}→{b['retries']}|")
 o+=['','|组|RTO短/长|真实第2票开始|BIDI门控票|5块B/A平均比值及改善块|','|---|---:|---:|---:|---|']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)] for i in (0,1));q=block_ratios(g)
  o.append(f"|{k}|{a['rto_single']}/{a['rto_bulk']}→{b['rto_single']}/{b['rto_bulk']}|{a['overlap_starts']}→{b['overlap_starts']}|{a['new_stats']['bidi_defers']}→{b['new_stats']['bidi_defers']}|"+' / '.join(f'{v:.3f}'for v in q)+f'；{sum(v<1 for v in q)}/5|')
 o+=['','### READY五段微秒精细测量','绝对时间为同MCU本地32位微秒，短窗口取模校验。逐worker stage统计并非同一批最大值的和。READY为业务结果准备完成；Notify为给sem之前；Scheduled为RTOS选择任务后、PMA安装前第一观测；PMA为权限安装与校验返回；Resume为异常frame复制之后、实际mret之前。后两段包括测量和trampoline开销，不当成纯CSR硬件耗时。每个正式worker都有成功阶段记录（负面保护用例另算）。','|组|记录数每臂|READY→Notify P95 µs|Notify→Sched|Sched→PMA|PMA→Resume|总READY→Resume P95|早唤醒workers|','|---|---:|---:|---:|---:|---:|---:|---:|']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)]for i in (0,1)); x,y=a['stage_summary'],b['stage_summary'];keys=['ready_notify','notify_sched','sched_pma','pma_resume','ready_resume']
  assert all(x[q]['n']==y[q]['n'] and x[q]['n']>=100 for q in keys)
  o.append(f"|{k}|{x['ready_resume']['n']}+{y['ready_resume']['n']}|"+'|'.join(f"{x[q]['p95_us']}→{y[q]['p95_us']}"for q in keys)+f"|{a['wake_stats']['early_workers']}→{b['wake_stats']['early_workers']}|")
 o+=['','### 末片机会与短控/快速路径','末片分类只统计双方支持Bundle且成功提交的分片末片载体（包括末片重传）。先判真实候选，再判空间/格式/安全门控；无候选不等于所有几何都能搭载任何长度。无凑包timer。','|组|Bundle载体/子项|末片试次|无候选/空间不足/安全门控/成功（A→B）|快路命中/跳过Bundle|','|---|---:|---:|---:|---:|']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)]for i in (0,1));x,y=a['new_stats'],b['new_stats']
  sums=lambda v,key:sum(d[key] for r in g['rows'] if r['variant']==v for d in r['delta'])
  outcome=lambda q:'/'.join(str(q[u]) for u in ('tail_no_candidate','tail_no_room','tail_guarded','tail_packed'))
  assert all(q['tail_trials']==sum(q[u] for u in ('tail_no_candidate','tail_no_room','tail_guarded','tail_packed')) for q in (x,y))
  o.append(f"|{k}|{a['bundle_tx']}/{sums(0,'bundle_items_tx')}→{b['bundle_tx']}/{sums(1,'bundle_items_tx')}|{x['tail_trials']}→{y['tail_trials']}|{outcome(x)}→{outcome(y)}|{x['fast_admit']}/{x['fast_skip']}→{y['fast_admit']}/{y['fast_skip']}|")
 o+=['','### 任务CPU、内存及短控单独延迟','|组|非空闲%（双板）|Owner ms/批（两板合计）|WiFi ms/批|Worker已结算 µs/任务|','|---|---:|---:|---:|---:|']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)]for i in (0,1))
  def task(v,f): return sum(q[f] for q in v['cpu'])/100000 if all(q[f] is not None for q in v['cpu']) else None
  cpu=lambda v:'/'.join(f"{q['nonidle_pct']:.1f}"if q['nonidle_pct'] is not None else 'NA' for q in v['cpu'])
  wr=lambda i:st.mean(w['run_accounted_us'] for r in g['rows'] if r['variant']==i for c in r['cases']for w in c['workers'])
  df=lambda p,q:f'{p:.2f}→{q:.2f}' if p is not None and q is not None else 'NA'
  o.append(f"|{k}|{cpu(a)}→{cpu(b)}|{df(task(a,'owner_delta_us'),task(b,'owner_delta_us'))}|{df(task(a,'wifi_delta_us'),task(b,'wifi_delta_us'))}|{wr(0):.1f}→{wr(1):.1f}|")
 o+=['','CPU是FreeRTOS实际调度计时；采样窗口含诊断/串口/idle等待，worker为销毁前已结算时间下界（不结算部分属于other，不解释为空闲）。每个组最后一批两板heap顺序：内部free/min/largest、PSRAM free/min/largest（B）；min是boot内历史低水位。']
 for k,g in groups.items():
  a,b=(g['aggregate'][str(i)]for i in (0,1))
  o.append(f"- {k}: A={a['heap_after_last']}；B={b['heap_after_last']}。")
  for typ in ('signal','lock','unlock'):
   if a.get(typ) and b.get(typ):
    x,y=a[typ],b[typ];o.append(f"  - {typ}：均值 {ms(x['mean_us'])}→{ms(y['mean_us'])} ms，P95 {ms(x['p95_us'])}→{ms(y['p95_us'])} ms。")
 partial=[(k,len(g['rows']))for k,g in z['cohorts'].items() if k not in groups]
 if partial:o+=['','未完整组不计入正式100+100：'+str(partial)]
 o+=[f'正式完整组 {len(groups)}/10，{200*len(groups)} 批，{sum(v["pages"] for g in groups.values() for v in g["aggregate"].values())} 页。']
 return '\n'.join(o).replace('\n=\n','\n\n'),groups
def trace_report(files):
 o=['Trace独立小批，不当作100批统计，不跨MCU减绝对时钟。RX callback是硬件接收时间的本机记录，dispatch及auth为owner处理；TX_DRIVER_ENQUEUE是本地额度预留，TX_SUBMIT是调用SDK之前，SDK TX callback仅聚合pending/status无逐包身份。重传按本机id/seq/fragment与对端已验收内容建立身份关联，不进行跨端延迟运算。','']
 for f in files:
  z=load(f)
  for ix,r in enumerate(z['traces']):
   o.append(f"**{f.parent.name} probe {ix+1}: {r['workload']} profile {r['profile']}**")
   allrx=[]; alltx=[]
   for i,t in enumerate(r['trace']):
    events=t['events']; c=Counter(e['ev']for e in events)
    key=lambda e:(e['type'],e['peer'],e['id'],e['seq'],e['flags'])
    def matched(a,b):
     left=defaultdict(list)
     for e in events:
      if e['ev']==a:left[key(e)].append(e['ts'])
     ds=[]
     # preserve order same local window; event ring index per source
     for e in events:
      if e['ev']==b and left[key(e)]:
       ds.append(dur(left[key(e)].pop(0),e['ts']))
     return [d for d in ds if d is not None]
    rx=matched(11,12); tx=matched(30,8)
    failures=Counter(e['aux'] for e in events if e['ev']==10)
    retries=[e for e in events if e['ev']==14]
    long=[e for e in retries if e['type']==46]
    o.append(f"- node{i+1}: valid={t['valid']}, {len(events)}事件/丢失{sum(x['dropped']for x in t['ends'])}；RX→dispatch {desc(rx)}；额度保留→SDK提交 {desc(tx)}；SDK回调status={dict(failures)}；匹配反馈{c[13]}；软件retry 快修/定时/长页={sum(q['aux']==1 for q in retries)}/{sum(q['aux']==0 for q in retries)}/{len(long)}；发布{c[16]}；通知{c[26]}。")
    alltx.append(long);allrx.append(events)
   # Receiver authenticated arrival of same sequence+fragment more than once is
   # evidence of duplication, not per-attempt air loss or guaranteed timing.
   for i in (0,1):
    peer=allrx[1-i]; sent=alltx[i]
    rows=[]
    for e in sent:
     received=[v for v in peer if v['ev']==25 and v['type']==46 and v['id']==e['id'] and v['seq']==e['seq'] and (v['flags']&63)==(e['flags']&63)]
     pubs=[v for v in peer if v['ev']==16 and v['id']==e['id']]
     later=any(dur(q['ts'],p['ts']) is not None for q in pubs for p in received)
     rows.append((len(received)>=2,later))
    if rows:o.append(f"  - node{i+1} {len(rows)}条长页retry：对端同id/seq/片≥2次认证={sum(x for x,y in rows)}，有对端本地发布后同片认证={sum(y for x,y in rows)}；不能跨板比较源端retry与对端发布的绝对时刻。")
 return '\n'.join(o)
def csv_export(groups,files):
 summary=[]; batches=[]; stamps=[]
 for k,g in groups.items():
  for i,a in g['aggregate'].items():
   r={'cohort':k,'variant':i,'n':a['n'],'pages':a['pages']}
   r.update({'mean_us':a['scope_local_max']['mean_us'],'p50_us':a['scope_local_max']['p50_us'],'p95_us':a['scope_local_max']['p95_us'],'throughput_kib_s':a['local_duration_pages_per_s']*4})
   for q in ('frames','retries','rto_single','rto_bulk','overlap_starts','bundle_tx','bundle_tail'):r[q]=a[q]
   r.update(a['new_stats']);r.update(a['wake_stats'])
   for q,v in a['stage_summary'].items():r[q+'_p95_us']=v['p95_us']
   summary.append(r)
  for j,r in enumerate(g['rows']):
   base=dict(cohort=k,batch=j+1,variant=r['variant'],direction=r['direction'],pages=r['pages'],profile='-'.join(map(str,r['profile'])),host_wall_us=r['host_wall_us'])
   for i in (0,1):
    c=next((v for v in r['cases']if v['node']==i+1),None)
    if c:
     base[f'n{i+1}_scope_us']=c['case']['us'];base[f'n{i+1}_joint_us']=c['case']['joint_us']
     for w in c['workers']:
      j2=w['worker']; pre=f'n{i+1}_w{j2}_'
      for q in ('first_us','first_at_us','run_accounted_us','timing_valid','ready_at','notify_at','sched_at','pma_at','resume_at'):
       base[pre+q]=w[q]
      for q,v in w.get('stage_us',{}).items():base[pre+q+'_us']=v
     if c['mix']:
      for q in ('signal_us','lock_us','unlock_us'):base[f'n{i+1}_{q}']=c['mix'].get(q)
    for q,v in r['delta'][i].items():base[f'n{i+1}_{q}']=v
    for q,v in r['cpu'][i].items():base[f'n{i+1}_cpu_{q}']=v
   batches.append(base)
 for f in files:
  z=load(f)
  for ix,r in enumerate(z['traces']):
   for t in r['trace']:
    for event in t['events']:stamps.append(dict(phase=f.parent.name,probe=ix+1,profile='-'.join(map(str,r['profile'])),workload=r['workload'],**event))
 for name,rows in [('v3-cohorts.csv',summary),('v3-batches.csv',batches),('v3-trace.csv',stamps)]:
  if not rows:continue
  fields=list(dict.fromkeys(k for r in rows for k in r))
  with (D/name).open('w',encoding='utf8',newline='') as f:
   w=csv.DictWriter(f,fieldnames=fields,lineterminator='\n');w.writeheader();w.writerows(rows)
 print('csv',len(summary),len(batches),len(stamps))
if __name__=='__main__':
 z=load(FORMAL);r,g=report(z);(D/'results-v3.md').write_text(r,encoding='utf8')
 files=[SMOKE,FORMAL]
 (D/'trace-v3.md').write_text(trace_report(files),encoding='utf8')
 csv_export(g,files)
 print('completed',len(g),list(g))
