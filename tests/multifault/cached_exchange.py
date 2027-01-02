"""Read-only replay of a tagged, completed board command; no business retry."""
import re
import time


class CachedExchange:
    def __init__(self,link,command,kind,tag,*,timeout=45,flush_after=2.7):
        self.l=link;self.command=command;self.kind=kind;self.tag=tag
        self.start=link.send(command)
        self.deadline=time.monotonic()+timeout;self.flush_after=flush_after
        self.replayed=False;self.end=None;self.rows=[];self.window_start=self.start;self.window_end=None

    def left(self):
        t=self.deadline-time.monotonic()
        if t<=0:raise TimeoutError(f"exchange deadline: {self.command}")
        return t

    def locate(self,pattern,after,delay):
        self.l.wait(pattern,after=after,timeout=delay)
        rx=re.compile(pattern)
        with self.l.cv:
            for i in range(after,len(self.l.data)):
                if rx.search(self.l.data[i]):
                    return i,self.l.data[i]
        raise RuntimeError("observed result vanished")

    def read(self,patterns):
        """Collect complete exact rows; replay the entire immutable response on
        any missing row, not a mix of original and replay rows."""
        try:
            rows=[];end=self.start-1
            # All rows printed in program order before the next command.
            for p in patterns:
                i,line=self.locate(p,self.start,min(self.flush_after,self.left()))
                rows.append(line);end=max(end,i)
            self.rows=rows;self.end=end;self.window_start=self.start;self.window_end=end+1
            return rows
        except TimeoutError:
            if self.replayed:raise
        return self.replay(patterns)

    def replay(self,patterns):
        if self.replayed:raise TimeoutError("second replay forbidden")
        self.replayed=True
        self.l.event("mf_cached_replay",original=self.command,reply_kind=self.kind,tag=self.tag)
        start=self.l.send(f"LAST {self.kind} {self.tag}")
        # Do not mix delayed original lines and replay. Match complete replay
        # between its separately validated envelope; no second LAST on loss.
        begin_pattern=rf"^FULL MFLAST_BEGIN kind={self.kind} sid={self.tag} count=(\d+)$"
        end_pattern=rf"^FULL MFLAST_END kind={self.kind} sid={self.tag} count=(\d+)$"
        begin,begin_line=self.locate(begin_pattern,start,self.left())
        end,end_line=self.locate(end_pattern,begin+1,self.left())
        n=int(re.fullmatch(begin_pattern,begin_line)[1])
        assert n==int(re.fullmatch(end_pattern,end_line)[1])==end-begin-1,(begin_line,end_line)
        with self.l.cv:available=self.l.data[begin+1:end]
        rows=[]
        for p in patterns:
            matched=[r for r in available if re.search(p,r)]
            if len(matched)!=1:raise RuntimeError(f"cached row missing/duplicate: {p}")
            rows.append(matched[0])
        self.end=end;self.rows=rows;self.window_start=begin+1;self.window_end=end
        self.l.event("mf_cached_replay_resolved",original=self.command,reply_kind=self.kind,tag=self.tag)
        return rows
