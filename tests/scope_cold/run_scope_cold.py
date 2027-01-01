"""Strict non-flashing serial orchestrator. Identities/snapshots are independently
checked before installation. No reboot, flash access, or automatic retry."""
from pathlib import Path
import argparse,json,re,secrets,threading,time
import serial

def require(cond,why):
    if not cond:raise RuntimeError(why)
def fields(line):
    return {k:int(v) for k,v in re.findall(r"([a-zA-Z0-9_]+)=(-?\d+)(?=\s|$)",line)}

class Link:
    def __init__(self,port,node,out):
        self.port=port;self.node=node;self.lines=[];self.cv=threading.Condition()
        self.stop=False;self.error=None
        self.dev=serial.Serial(port=None,baudrate=115200,timeout=.1,write_timeout=2)
        self.dev.port=port;self.dev.dtr=False;self.dev.rts=False;self.dev.open()
        self.log=(out/f"node{node}.log").open("wb")
        self.thread=threading.Thread(target=self.read,daemon=True);self.thread.start()
    def read(self):
        buf=b""
        try:
            while not self.stop:
                b=self.dev.read(max(1,min(self.dev.in_waiting,8192)))
                if not b:continue
                self.log.write(b);self.log.flush();buf+=b
                while b"\n" in buf:
                    x,buf=buf.split(b"\n",1);line=x.rstrip(b"\r").decode("utf-8","replace")
                    with self.cv:self.lines.append(line);self.cv.notify_all()
                    if line.startswith(("SCOPECOLD","code_fault,")):print(self.port,line,flush=True)
                require(len(buf)<65536,f"{self.port}: oversized line")
        except Exception as e:
            with self.cv:self.error=str(e);self.cv.notify_all()
    def pos(self):
        with self.cv:return len(self.lines)
    def wait(self,pat,start=0,timeout=35):
        rx=re.compile(pat);end=time.monotonic()+timeout
        with self.cv:
            while True:
                require(self.error is None,f"{self.port}: {self.error}")
                for line in self.lines[start:]:
                    if line.startswith(("SCOPECOLD FAIL","SCOPECOLD REFUSED","SCOPECOLD CONSUMED_OR_UNAVAILABLE")) or any(x in line for x in ("Guru Meditation","assert failed","abort()","Backtrace:")):
                        raise RuntimeError(f"{self.port}: {line}")
                    if rx.fullmatch(line):return line
                rem=end-time.monotonic();require(rem>0,f"{self.port}: timeout at {pat}")
                self.cv.wait(min(.25,rem))
    def send(self,text):
        n=self.pos();p=(text+"\n").encode()
        require(self.dev.write(p)==len(p),f"{self.port}: short command write")
        self.dev.flush();return n
    def since(self,n,prefix):
        with self.cv:return [x for x in self.lines[n:] if x.startswith(prefix)]
    def close(self):
        self.stop=True;self.thread.join(1);self.dev.close();self.log.close()

def check_stat(link,start,provider_expected=None):
    row=fields(link.wait(r"SCOPECOLD STAT node=.*",start))
    require(row.get("node")==link.node and row.get("phy_ok")==1 and row.get("auth")==0 and row.get("bad")==0,"bad role/PHY/auth/provider")
    if provider_expected is not None:
        p1,p2=provider_expected
        require(all(row.get(f"p1c{i}")==p1 and row.get(f"p2c{i}")==p2 for i in range(4)),"provider chunk count mismatch")
        require(row.get("bytes")==16252*(p1+p2),"provider bytes mismatch")
    return row

def phase(req,prov,cmd,expected,pc):
    start=req.send(cmd)
    tag="HOT30000" if cmd=="HOT" else cmd
    row=fields(req.wait(r"SCOPECOLD STEP case="+tag+r" .*",start))
    req.wait(r"SCOPECOLD PASS "+tag+r"(?: value=\d+)?",start)
    for k,v in expected.items():require(row.get(k)==v,f"{tag}: {k}={row.get(k)} != {v}")
    require(row.get("us",0)>0 and row.get("auth")==0 and row.get("errors")==0 and row.get("pull_errors")==0,"bad timed scope")
    faults=req.since(start,"code_fault,")
    if pc is None:require(not faults,"hot execution faulted")
    else:require(len(faults)==1 and f"mcause=2,mepc={pc:08x}," in faults[0],"missing original guarded PC fault")
    storage=[fields(x) for x in req.since(start,"SCOPECOLD STORAGE ")]
    require(storage and storage[-1].get("program")==expected["whole"]*16384 and
        all(x.get("erase_calls")==0 and x.get("erase_sectors")==0 for x in storage),"storage counter violation")
    if cmd=="COLD1":
        neg=fields(req.wait(r"SCOPECOLD NEG .*",start))
        require(neg=={"abi":10,"version":10,"body":0},"invalid ABI/version accepted")
        owner=fields(req.wait(r"SCOPECOLD OWNER_REJECT .*",start))
        require(owner=={"rc":1,"body":0},"network-owner scope not rejected")
    if cmd=="HOT":
        concurrent=fields(req.wait(r"SCOPECOLD CONCURRENT .*",start))
        cancel=fields(req.wait(r"SCOPECOLD CANCEL .*",start))
        unload=fields(req.wait(r"SCOPECOLD UNLOAD .*",start))
        require(concurrent=={"rc":0,"scope":2,"stop":2,"evict":2,"foreign_snapshot":0,"body":0},"concurrency/fencing violation")
        require(cancel=={"rc":6,"calls":1,"recover":0},"cancel replay/recovery failure")
        require(unload.get("offline",0)!=0 and unload.get("body")==0,"stopped loader accepted")
        req.wait(r"SCOPECOLD COMPLETE manual=1 run_disabled=1",start)
    pstat=check_stat(prov,prov.send("STAT"),(1,0) if cmd=="COLD1" else (1,1))
    rstat=check_stat(req,req.send("STAT"))
    return dict(case=tag,request=row,provider=pstat,requester=rstat,storage=storage,trap_log=faults)

def parse_args(argv=None):
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out",required=True,type=Path)
    p.add_argument("--requester-port",required=True,help="operator-verified requester running FIXTURE_NODE=2")
    p.add_argument("--provider-port",required=True,help="operator-verified provider running FIXTURE_NODE=1")
    run=p.add_mutually_exclusive_group(required=True)
    run.add_argument("--check-only",action="store_true");run.add_argument("--run",action="store_true")
    p.add_argument("--allow-requester-scratch",action="store_true",
        help="acknowledge separately authorized requester [0x600000,0x608000), max 32768 programmed bytes, zero erases")
    a=p.parse_args(argv)
    if not a.requester_port.strip() or not a.provider_port.strip() or a.requester_port.strip().casefold()==a.provider_port.strip().casefold():
        p.error("provide the two distinct verified requester/provider ports")
    if a.run!=a.allow_requester_scratch:
        p.error("--allow-requester-scratch is required only with --run, after explicit authorization")
    return a

def main():
    a=parse_args()
    a.out.mkdir(parents=True,exist_ok=False)
    links=[];summary={"result":"INCOMPLETE","check_only":a.check_only,"steps":[],
        "roles":{"1":"provider","2":"requester"},
        "scratch_write_scope":{"node":2,"start":0x600000,"end_exclusive":0x608000,"max_program_bytes":32768,"max_erase_sectors":0}}
    try:
        prov=Link(a.provider_port,1,a.out);links.append(prov)
        req=Link(a.requester_port,2,a.out);links.append(req)
        for l in links:
            l.wait(fr"SCOPECOLD READY node={l.node} hw=16384 manual=1 blank_required={int(l.node==2)} max_program={32768 if l.node==2 else 0} max_erase=0")
        if a.check_only:summary["result"]="READY_ONLY";return 0
        nonce=secrets.token_hex(16)
        for l in links:l.send("RUN "+nonce)
        for l in links:l.wait(fr"SCOPECOLD ONLINE node={l.node} secure=1 phy=HT20_72.2 frame=1470")
        summary["steps"].append(phase(req,prov,"COLD1",dict(value=4294967295,sum=524800,guard_faults=1,faults=1,downloads=1,bytes=16252,whole=1,pulls=0,pull_bytes=16252),0x42780020))
        summary["steps"].append(phase(req,prov,"COLD2",dict(value=1049600,sum=1049600,guard_faults=1,faults=1,downloads=1,bytes=16252,whole=2,pulls=0,pull_bytes=32504),0x42784008))
        summary["steps"].append(phase(req,prov,"HOT",dict(value=900000000,sum=900000000,guard_faults=0,faults=0,downloads=0,bytes=0,whole=2,pulls=0,pull_bytes=32504),None))
        summary["result"]="PASS";return 0
    except Exception as e:
        summary["error"]=str(e)
        print("FAIL",e,flush=True);return 1
    finally:
        for l in links:l.close()
        (a.out/"summary.json").write_text(json.dumps(summary,indent=2)+"\n",encoding="utf-8")
if __name__=="__main__":raise SystemExit(main())
