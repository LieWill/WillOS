"""Executable design sketch, not a firmware implementation. No network/RTOS timing claims."""
from dataclasses import dataclass,field
from collections import deque
import unittest
@dataclass
class MutexHome:
    # IDs include object generation, participant boot epoch and per-epoch op id.
    epoch:int=1; serial:int=0; holder:tuple|None=None; token:tuple|None=None
    queue:deque=field(default_factory=deque);terminal:dict=field(default_factory=dict)
    sealed:bool=False;visibility:int=0
    def acquire(self,req):
        if self.sealed or req[0]!=self.epoch:return ('STALE',)
        if req in self.terminal:return self.terminal[req]
        if req==self.holder:return ('GRANT',self.token,self.visibility)
        if req not in self.queue:self.queue.append(req)
        self.advance()
        return ('GRANT',self.token,self.visibility) if self.holder==req else ('QUEUED',)
    def advance(self):
        if not self.sealed and self.holder is None and self.queue:
            self.holder=self.queue.popleft();self.serial+=1
            self.token=(self.epoch,self.serial,self.holder)
    def cancel(self,req):
        if req in self.terminal:return self.terminal[req]
        if self.sealed or req[0]!=self.epoch:return ('STALE',)
        if req==self.holder:return ('ALREADY_GRANTED',self.token)
        if req in self.queue:self.queue.remove(req)
        self.terminal[req]=('CANCELLED',);return self.terminal[req]
    def release(self,req,token,publish,barrier_ok):
        if req in self.terminal:return self.terminal[req]
        if self.sealed or req!=self.holder or token!=self.token:return ('STALE',)
        if not barrier_ok or publish<self.visibility:return ('NOT_PUBLISHED',)
        self.visibility=publish;self.holder=self.token=None;self.terminal[req]=('RELEASED',)
        self.advance();return self.terminal[req]
    def restart(self):
        # Volatile mode cannot prove previous holder quiesced. No automatic grants.
        self.sealed=True;self.holder=self.token=None;self.queue.clear();self.terminal.clear()
    def recover(self,fenced):
        if not self.sealed or not fenced:return False
        self.epoch+=1;self.serial=0;self.sealed=False;return True
@dataclass
class EventHome:
    epoch:int=1;seq:int=0;seen:dict=field(default_factory=dict);waits:dict=field(default_factory=dict)
    ready:dict=field(default_factory=dict)
    def signal(self,request):
        if request[0]!=self.epoch:return ('STALE',)
        if request not in self.seen:
            self.seq+=1;self.seen[request]=self.seq
            # Store a terminal reply *and* make it ready for delivery during this
            # owner dispatch. A queued waiter does not have to issue a new wait.
            for waiter,after in tuple(self.waits.items()):
                if self.seq>after:
                    self.ready[waiter]=self.seq;del self.waits[waiter]
        return ('OBSERVED',self.seen[request])
    def wait(self,req,after):
        if req[0]!=self.epoch:return ('STALE',)
        # Checking and queuing are one atomic owner event; replay sees latest state.
        if req in self.ready:return ('READY',self.ready[req])
        if self.seq>after:self.ready[req]=self.seq;return ('READY',self.seq)
        self.waits[req]=after;return ('QUEUED',)
@dataclass
class RetireWindow:
    # One authenticated (peer, boot/session). Only confirmed terminal operations
    # can advance the contiguous watermark. No out-of-order hole becomes fresh.
    width:int=4;floor:int=0
    state:dict=field(default_factory=dict)
    def begin(self,n):
        if n<=self.floor:return 'RETIRED'
        if n>self.floor+self.width:return 'WINDOW'
        if n in self.state:return self.state[n]
        self.state[n]='ACTIVE';return 'NEW'
    def finish_and_ack(self,n):
        if self.state.get(n)!='ACTIVE':return False
        self.state[n]='ACKED'
        while self.state.get(self.floor+1)=='ACKED':
            self.floor+=1;del self.state[self.floor]
        return True

def request(n,client=1,boot=1,generation=1):return (generation,client,boot,n)
class Design(unittest.TestCase):
    def test_queued_fifo_and_duplicate(self):
        m=MutexHome();a,b,c=(request(1,i) for i in (1,2,3));g=m.acquire(a);self.assertEqual(g,m.acquire(a))
        self.assertEqual(m.acquire(b),('QUEUED',));self.assertEqual(m.acquire(b),('QUEUED',));m.acquire(c)
        self.assertEqual(tuple(m.queue),(b,c));self.assertEqual(m.release(a,g[1],8,True),('RELEASED',))
        self.assertEqual(m.release(a,g[1],8,True),('RELEASED',));self.assertEqual(m.holder,b)
        self.assertEqual(m.acquire(b)[2],8);self.assertEqual(m.acquire(a),('RELEASED',))
    def test_cancel_race_and_timeout_unknown(self):
        m=MutexHome();a,b=request(1),request(2);ga=m.acquire(a);m.acquire(b)
        self.assertEqual(m.cancel(b),('CANCELLED',));self.assertEqual(m.acquire(b),('CANCELLED',))
        self.assertEqual(m.cancel(a),('ALREADY_GRANTED',ga[1]))
        self.assertEqual(m.holder,a) # no local timeout, missing ACK or cancel revokes a grant
    def test_stale_fence_and_visibility(self):
        m=MutexHome();a,b=request(1),request(2);ga=m.acquire(a);m.acquire(b)
        self.assertEqual(m.release(a,ga[1],1,False),('NOT_PUBLISHED',));self.assertEqual(m.holder,a)
        m.release(a,ga[1],10,True);gb=m.acquire(b)
        self.assertEqual(gb[2],10);self.assertNotEqual(ga[1],gb[1]);self.assertEqual(m.release(b,ga[1],11,True),('STALE',))
        self.assertEqual(m.release(b,gb[1],9,True),('NOT_PUBLISHED',))
    def test_restart_fails_closed(self):
        m=MutexHome();a=request(1);ga=m.acquire(a);m.restart()
        for req in [a,request(1,2)]:self.assertEqual(m.acquire(req),('STALE',))
        self.assertFalse(m.recover(False));self.assertTrue(m.recover(True))
        self.assertEqual(m.release(a,ga[1],7,True),('STALE',));self.assertEqual(m.acquire(a),('STALE',))
        fresh=request(1,2,2,2);self.assertEqual(m.acquire(fresh)[0],'GRANT')
    def test_signal_wait_no_lost_edge(self):
        e=EventHome();s,w=request(1),request(1,2)
        self.assertEqual(e.wait(w,0),('QUEUED',));self.assertEqual(e.signal(s),('OBSERVED',1));self.assertEqual(e.signal(s),('OBSERVED',1))
        self.assertEqual(e.wait(w,0),('READY',1));self.assertEqual(e.wait(request(2,2),0),('READY',1))
        self.assertEqual(e.wait(request(3,2),1),('QUEUED',));e.signal(request(2));self.assertEqual(e.wait(request(3,2),1),('READY',2))
    def test_waiter_is_notified_without_repolling(self):
        e=EventHome();w=request(7,2);s=request(1)
        e.wait(w,0);e.signal(s);self.assertEqual(e.ready[w],1);self.assertEqual(e.waits,{})
        e.signal(request(2));e.signal(s)
        self.assertEqual(e.wait(w,0),('READY',1)) # lost READY replay stable for this wait op
    def test_bounded_replay_window(self):
        win=RetireWindow(3)
        for n in (2,3,1):self.assertEqual(win.begin(n),'NEW')
        self.assertEqual(win.begin(4),'WINDOW');win.finish_and_ack(3);win.finish_and_ack(2)
        self.assertEqual(win.floor,0);self.assertEqual(win.begin(2),'ACKED')
        win.finish_and_ack(1);self.assertEqual(win.floor,3)
        self.assertEqual(win.begin(1),'RETIRED');self.assertEqual(win.begin(4),'NEW')
        self.assertFalse(win.finish_and_ack(5));self.assertLessEqual(len(win.state),win.width)
    def test_reorder_enumeration(self):
        from itertools import permutations
        a,b=request(1),request(1,2);ops=('A','B','a','b','C')
        for order in permutations(ops):
            m=MutexHome();issued={}
            for op in order:
                if op in ('A','B','a','b'):
                    req=a if op in ('A','a') else b;reply=m.acquire(req)
                    if reply[0]=='GRANT':
                        issued.setdefault(req,reply[1]);self.assertEqual(reply[1],issued[req])
                else:m.cancel(b)
                self.assertLessEqual(len(issued),1);self.assertEqual(len(m.queue),len(set(m.queue)))
if __name__=='__main__':unittest.main()
