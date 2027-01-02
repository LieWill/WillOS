from pathlib import Path
import sys,time,secrets
import run_three as r
def start_stagger(self):
    self.epoch=time.time_ns()//1000000
    pmk=secrets.token_hex(16);keys={(a,b):secrets.token_hex(16) for a in range(3) for b in range(a+1,3)}
    try:
        for i in range(3):
            a,b=[j for j in range(3) if j!=i]
            self.boards[i].send(f"RUN3 {i+1} {self.boards[a].mac} {self.boards[b].mac} {pmk} {keys[tuple(sorted((i,a)))]} {keys[tuple(sorted((i,b)))]} {self.epoch+i}")
            self.boards[i].until(f"ST RTREADY {i+1}".encode(),15)
            time.sleep(.7)
    finally:
        del pmk,keys
    for i in range(3):
        self.boards[i].until(f"ST STATE {i+1} 1".encode(),15)
    for n in range(3):
        self.parallel(lambda i:self.cmd(i,"SESSION",f"ST SESSION node={i+1} epoch={self.epoch+i} mode=0 live=1"),range(3))
        time.sleep(.5)
    for i in range(3):
        self.cmd(i,f"GEN {self.epoch+10}","ST GEN")
        self.cmd(i,"DEFINE","ST DEFINE")
    self.configure(0);self.allocate();self.settle()
old_plan=r.plan
def plan(name,role):
    if name=="fixed":return old_plan("single",0)
    return old_plan(name,role)
r.plan=plan
r.WORKLOADS=r.WORKLOADS+("fixed",)
r.Runner.start=start_stagger
r.main()
