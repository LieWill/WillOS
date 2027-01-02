"""Small, independent natural-rotation trace probes; never performance cohorts."""
import run_three as r

def capture(self,args,prior):
    assert args.nodes==3 and args.matrix==['single']
    if prior:self.resume(prior)
    else:self.start()
    self.verify_owners('steady-single-trace','before')
    self.summary['trace_cases']=[];self.summary['warm_rows']=[]
    counts=[0,0];prev=None
    for v in r.abba_batches(args.batches,args.block):
        mode=args.modes[v]
        if prev!=v:
            for _ in range(args.warm_batches):
                self.summary['warm_rows'].append(self.batch('single',self.owner[0],mode,v))
            self.checkpoint()
        prev=v
        row=self.batch('single',self.owner[0],mode,v,trace=True)
        def dump(i):
            b=self.boards[i];b.trace_lines=[]
            try:
                b.send('DUMP');b.until(b'ST END ',40)
                return r.trace_records(b.trace_lines)
            finally:b.trace_lines=None
        traces=self.parallel(dump,range(self.n));counts[v]+=1
        self.summary['trace_cases'].append(dict(name='single',variant=v,row=row,traces=traces,stages=r.trace_local_stages(row,traces),valid=all(t['valid']for t in traces)))
        self.checkpoint()
        print(counts,mode,row['flows'][0]['batch']['acquired_us'],[t['valid']for t in traces],flush=True)
    assert counts==[args.batches,args.batches]
    self.verify_owners('steady-single-trace','after');self.summary['completed'].append('single');self.checkpoint()

r.Runner.run=capture
r.main()
