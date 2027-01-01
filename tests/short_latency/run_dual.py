"""Authorized ESP32-C61 benchmark; initializes no Flash. Originals/backup in adjacent lab folder.
Pass two verified ports, output dir, and reference identity logs. Does not log pairing material.
All timestamps in R/S records are captured by the corresponding MCU, never by this host."""
from pathlib import Path
import re, time, threading, secrets, sys, argparse
from serial.tools.list_ports import comports
from esptool.targets.esp32c61 import ESP32C61ROM
import serial
from concurrent.futures import ThreadPoolExecutor
if not __debug__:
 raise RuntimeError("Run the bench without -O (identity checks are required)")
def validate_port(port):
 if not re.fullmatch(r"COM[1-9][0-9]*",port):
  raise ValueError("Use an explicit Windows COM serial label, never a filesystem path")
 return port
class Board:
 def __init__(self,port,expect,out):
  self.port=validate_port(port);self.mac=expect.replace(':','').lower();self.out=out
  ps={p.device:p for p in comports() if (p.vid,p.pid)==(0x303a,0x1001)}
  assert port in ps
 def open(self):
  h=serial.Serial(port=None,baudrate=115200,timeout=.12,write_timeout=3);h.dtr=h.rts=False;h.port=self.port;h.open();return h
 def reset(self):
  h=self.open()
  try:
   rom=ESP32C61ROM(h,115200);rom.connect('default-reset');assert bytes(rom.read_mac()).hex()==self.mac
   try:rom.watchdog_reset()
   except (OSError,serial.SerialException):pass
  finally:h.close()
  self.log=(self.out/(self.port+'.log')).open('ab')
  t=time.monotonic()+30
  while True:
   try:self.h=self.open();break
   except (OSError,serial.SerialException):
    if time.monotonic()>t:raise
    time.sleep(.12)
  self.buf=b'';self.until(b'ST READY',35)
 def send(self,text):self.h.write(text.encode()+b'\n');self.h.flush()
 def until(self,prefix,tmo=20):
  end=time.monotonic()+tmo
  while time.monotonic()<end:
   while b'\n' not in self.buf and time.monotonic()<end:self.buf+=self.h.read(max(1,self.h.in_waiting))
   if b'\n' not in self.buf:break
   ln,self.buf=self.buf.split(b'\n',1);ln=ln.strip(b'\r')
   self.log.write(ln+b'\n')
   if b'ST FAIL' in ln or b'panic\'ed' in ln or b'assert failed' in ln:
    self.log.flush();raise RuntimeError(self.port+' '+ln[:160].decode(errors='replace'))
   if ln.startswith(prefix):
    self.log.flush();return ln.decode()
  self.log.flush();raise TimeoutError(self.port+' waiting for '+prefix.decode())
 def close(self):
  if hasattr(self,'h'):self.h.close()
  if hasattr(self,'log'):self.log.close()
def identity_ref(p,folder):
 x=(folder/(validate_port(p)+'-flash-id.log')).read_bytes().lower()
 ids=re.findall(rb'(?im)^\s*mac:\s*([0-9a-f:]{17})',x);assert len(ids)==1
 return ids[0].decode()
def main():
 p=argparse.ArgumentParser();p.add_argument('folder',type=Path);p.add_argument('out',type=Path);p.add_argument('--ports',nargs=2,required=True);p.add_argument('--policy',type=int,choices=[0,1],default=0);p.add_argument('--final-ready',action='store_true');p.add_argument('--repeat',type=int,default=2);p.add_argument('--tuning',action='store_true');p.add_argument('--focus',action='store_true');a=p.parse_args();a.out.mkdir(parents=True,exist_ok=False)
 if len(set(a.ports))!=2:raise ValueError("Specify different serial ports")
 b=[Board(x,identity_ref(x,a.folder),a.out) for x in a.ports]
 if b[0].mac==b[1].mac:raise ValueError("Specify two distinct verified devices")
 try:
  with ThreadPoolExecutor(2) as ex:list(ex.map(lambda x:x.reset(),b))
  if a.final_ready:print('both ST READY, no RUN');return
  pmk,lmk=secrets.token_hex(16),secrets.token_hex(16);ep=time.time_ns()//1000000
  for i,x in enumerate(b):x.send(f'RUN {i+1} {b[1-i].mac} {pmk} {lmk} {ep+i} {a.policy}')
  del pmk,lmk
  for i,x in enumerate(b): print(x.until(f'ST STATE {i+1} 1'.encode(),35),flush=True)
  b[0].send('INIT');page=b[0].until(b'ST PAGE').split();assert page[2]=='0';pg,gen=map(int,page[3:5]);time.sleep(.12)
  # No printing on device paths until the last operation returns. Both roles use
  # identical peer, encryption, channel, PHY/window/tick in all cohorts.
  for k in ('F','E'):
   b[1].send(f'BENCH {k} {pg} {gen} 4 4 0');b[1].until(b'ST DONE')
  cases=[('F',32,4,1),('E',32,4,1),('E',32,4,1),('F',32,4,1)]*a.repeat
  cases+=[('F',40,0,1),('E',40,0,1),('F',40,4,0),('E',40,4,0)]
  if a.tuning:
   # Interleave endpoint modes in reversed order across blocks; same firmware.
   pair=[(k,32,4,1,m) for m in (0,7,1,2,4) for k in ('F','E') if not(k=='F' and m==4)]
   cases=pair+pair[::-1]+[(k,32,4,1,m) for m in (0,7,7,0) for k in ('F','E')]
   cases += [(k,32,0,1,m) for m in (0,7,7,0) for k in ('F','E')]
   cases += [(k,32,4,0,m) for m in (0,7,7,0) for k in ('F','E')]
   if a.focus:
    cases=[(k,32,4,t,m) for t in (1,0) for m in (0,3,7,7,3,0) for k in ('F','E')]
  else: cases=[(*z,0) for z in cases]
  for i,(k,n,gap,detail,m) in enumerate(cases):
   case=f'{i:02d}-{k}-g{gap}-t{detail}'+(f'-m{m}' if a.tuning else '')
   for x in b:
    x.log.close();x.log=(a.out/(case+'-'+x.port+'.log')).open('wb')
    if a.tuning:
     x.send(f'TUNE {m}');x.until(f'ST TUNE {m}'.encode())
    x.send('STAT');x.until(b'ST STATS')
   if detail:b[0].send('ARM');b[0].until(b'ST ARMED')
   b[1].send(f'BENCH {k} {pg} {gen} {n} {gap} {detail}')
   print(case,b[1].until(b'ST DONE',20),flush=True)
   if detail:
    time.sleep(.008);b[0].send('STOP');b[0].until(b'ST STOPPED')
   for x in b:
    x.send('STAT');x.until(b'ST STATS')
    if detail:
     x.send('DUMP');end=x.until(b'ST END',50);assert 'overflow=0' in end
  print('COMPLETE',len(cases),flush=True)
 finally:
  for x in b:x.close()
if __name__=='__main__':main()
