from pathlib import Path
import sys,json
import run_three as r
def capture(self,args,prior):
    self.resume(prior);name="receipt-release-trace";self.verify_owners(name,"before")
    self.summary["trace_cases"]=[]
    counts=[0,0]
    for variant in r.abba_batches(args.batches,args.block):
        mode=args.modes[variant]
        role=self.owner[0]
        self.configure(mode);self.settle()
        self.parallel(lambda i:self.cmd(i,"ARM","ST ARMED"),range(3))
        row=self.batch("single",role,mode,variant)
        def dump(i):
            b=self.boards[i];b.send("DUMP");s=b.until(b"ST END ",30)
            assert "overflow=0" in s,s
            return s
        dumps=self.parallel(dump,range(3));counts[variant]+=1
        self.summary["trace_cases"].append(dict(mode=mode,role=role,row=row,dumps=dumps));self.checkpoint()
        print(counts,role,mode,row["flows"][0]["batch"]["acquired_us"],sum(d["receipt_wakes"] for d in row["delta"]),flush=True)
    assert counts==[args.batches,args.batches]
    self.verify_owners(name,"after");self.summary["completed"].append(name);self.checkpoint()
r.Runner.run=capture
r.main()
