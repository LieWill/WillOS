"""Pure mock regression: no serial module/hardware/SDK required."""
import re
import threading
import unittest
from safe_exchange import Exchange, last_observed


class Mock:
    def __init__(self, plan):
        self.plan=plan
        self.calls=[]
        self.events=[]
        self.data=[]
        self.cv=threading.Condition()

    def send(self, command):
        self.calls.append(command)
        n=len(self.data)
        self.data.extend(self.plan.pop(0))
        return n

    def wait(self, pattern, after=0, timeout=0):
        for line in self.data[after:]:
            if m:=re.search(pattern,line):
                return m
        raise TimeoutError(pattern)

    def event(self, kind, **fields):
        self.events.append((kind,fields))


class ExchangeTests(unittest.TestCase):
    def test_success_no_extra_io(self):
        l=Mock([["FULL MFSET node=1 status=0 ver=13 words=2048"]])
        x=Exchange(l,"SET 13 0:1 1:1")
        self.assertIn("ver=13",x.wait(r"^FULL MFSET .* ver=13 "))
        self.assertIsNone(x.finish())
        self.assertEqual(l.calls,["SET 13 0:1 1:1"])

    def test_buffered_set_one_stat(self):
        l=Mock([[],["FULL MFSET node=1 status=0 ver=13 words=2048","FULL NET node=1 tx=17"]])
        x=Exchange(l,"SET 13 0:1 1:1")
        self.assertIn("ver=13",x.wait(r"^FULL MFSET .* ver=13 "))
        self.assertEqual(x.finish(),"FULL NET node=1 tx=17")
        self.assertEqual(l.calls,["SET 13 0:1 1:1","STAT"])

    def test_partial_case_single_flush_shared_across_rows(self):
        l=Mock([["FULL MFWORK seq=4 worker=0 page=0"],
                ["FULL MFWORK seq=4 worker=1 page=1","FULL MFMULTI seq=4 contexts_peak=2","FULL MFCASE seq=4 mode=1", "FULL NET node=2 tx=20"]])
        x=Exchange(l,"CASE 4 1 13 0:1 1:1")
        x.wait(r"^FULL MFCASE seq=4 mode=1$")
        x.wait(r"^FULL MFWORK seq=4 worker=0 ")
        x.wait(r"^FULL MFWORK seq=4 worker=1 ")
        x.wait(r"^FULL MFMULTI seq=4 ")
        x.finish()
        self.assertEqual(l.calls,["CASE 4 1 13 0:1 1:1","STAT"])

    def test_missing_original_stat_does_not_substitute(self):
        l=Mock([[],["FULL MFSET node=1 status=0 ver=12 words=2048","FULL NET node=1 tx=21"]])
        x=Exchange(l,"SET 13 0:1 1:1")
        with self.assertRaises(TimeoutError):
            x.wait(r"^FULL MFSET .* ver=13 ")
        self.assertEqual(l.calls,["SET 13 0:1 1:1","STAT"])
        self.assertEqual(last_observed(l)["last_snapshot"],"FULL NET node=1 tx=21")

    def test_missing_extra_snapshot_fail(self):
        l=Mock([[],["FULL MFSET node=1 status=0 ver=13 words=2048"]])
        x=Exchange(l,"SET 13 0:1 1:1")
        x.wait(r"^FULL MFSET .* ver=13 ")
        with self.assertRaises(TimeoutError):
            x.finish()
        self.assertEqual(l.calls,["SET 13 0:1 1:1","STAT"])

    def test_stat_flush_consumes_both(self):
        l=Mock([[],["FULL NET node=1 tx=19","FULL NET node=1 tx=22"]])
        x=Exchange(l,"STAT")
        self.assertEqual(x.wait(r"^FULL NET"),"FULL NET node=1 tx=19")
        self.assertEqual(x.finish(),"FULL NET node=1 tx=22")
        self.assertEqual(l.calls,["STAT","STAT"])

    def test_no_second_stat_for_missing_secondary_row(self):
        l=Mock([[],["FULL MFCASE seq=4 mode=1", "FULL NET node=2 tx=20"]])
        x=Exchange(l,"CASE 4")
        x.wait(r"^FULL MFCASE seq=4 ")
        with self.assertRaises(TimeoutError):
            x.wait(r"^FULL MFWORK seq=4 worker=1 ")
        self.assertEqual(l.calls,["CASE 4","STAT"])


if __name__=="__main__":
    unittest.main()
