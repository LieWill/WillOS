import unittest
from cached_exchange import CachedExchange
from test_safe_exchange import Mock

class CacheReplay(unittest.TestCase):
 def test_no_extra_io(self):
  l=Mock([["FULL MFSET node=1 status=0 ver=9 words=1024 us=12"]])
  x=CachedExchange(l,"SET1 9 1:1",2,9)
  self.assertIn("ver=9",x.read([r"^FULL MFSET .*ver=9 .*us=\d+$"])[0])
  self.assertEqual(l.calls,["SET1 9 1:1"])
 def test_missing_row_exact_replay_envelope(self):
  l=Mock([["FULL MFCASE seq=4 mode=1"],["FULL MFWORK seq=4 worker=0 old", "FULL MFLAST_BEGIN kind=3 sid=4 count=3","FULL MFWORK seq=4 worker=0 good","FULL MFWORK seq=4 worker=1 good","FULL MFCASE seq=4 mode=1","FULL MFLAST_END kind=3 sid=4 count=3"]])
  x=CachedExchange(l,"CASE 4",3,4)
  rows=x.read([r"^FULL MFCASE seq=4 ",r"^FULL MFWORK seq=4 worker=0 .*good$",r"^FULL MFWORK seq=4 worker=1 .*good$"])
  self.assertTrue(all("old" not in r for r in rows))
  self.assertEqual(l.calls,["CASE 4","LAST 3 4"])
  self.assertEqual(len(l.data[x.window_start:x.window_end]),3)
 def test_short_probe_original_completes_before_replay_envelope(self):
  l=Mock([[],["FULL MFSET ver=9 old","FULL MFLAST_BEGIN kind=2 sid=9 count=1","FULL MFSET ver=9 complete","FULL MFLAST_END kind=2 sid=9 count=1"]])
  x=CachedExchange(l,"SET 9",2,9,flush_after=.250)
  self.assertEqual(x.read([r"^FULL MFSET ver=9 "]),["FULL MFSET ver=9 complete"])
  self.assertEqual(l.calls,["SET 9","LAST 2 9"])
 def test_wrong_replay_tag_fails(self):
  l=Mock([[],["FULL MFLAST_BEGIN kind=2 sid=8 count=1","FULL MFSET ver=8","FULL MFLAST_END kind=2 sid=8 count=1"]])
  x=CachedExchange(l,"SET 9",2,9)
  with self.assertRaises(TimeoutError):x.read([r"^FULL MFSET ver=9$"])
  self.assertEqual(l.calls,["SET 9","LAST 2 9"])
 def test_replay_missing_row_fails(self):
  l=Mock([["FULL MFCASE seq=4 mode=1"],["FULL MFLAST_BEGIN kind=3 sid=4 count=3","FULL MFCASE seq=4 mode=1","FULL MFLAST_END kind=3 sid=4 count=3"]])
  x=CachedExchange(l,"CASE 4",3,4)
  with self.assertRaises(AssertionError):x.read([r"^FULL MFWORK seq=4 worker=0 ",r"^FULL MFCASE seq=4 "])
  self.assertEqual(l.calls,["CASE 4","LAST 3 4"])
 def test_explicit_replay_after_alloc_incomplete(self):
  l=Mock([["FULL MFALLOC page=1 gen=1","FULL MFALLOC_DONE n=4"],["FULL MFALLOC page=2 gen=1","FULL MFLAST_BEGIN kind=1 sid=1 count=2","FULL MFALLOC page=1 gen=1","FULL MFALLOC_DONE n=4","FULL MFLAST_END kind=1 sid=1 count=2"]])
  x=CachedExchange(l,"ALLOC",1,1)
  x.read(["^FULL MFALLOC_DONE n=4$"])
  x.replay(["^FULL MFALLOC_DONE n=4$"])
  self.assertEqual(l.data[x.window_start:x.window_end],["FULL MFALLOC page=1 gen=1","FULL MFALLOC_DONE n=4"])
  self.assertEqual(l.calls,["ALLOC","LAST 1 1"])

if __name__=="__main__":unittest.main()
