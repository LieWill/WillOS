"""No-serial tests of exact ABBA cohort counts, balanced role assignment,
and representative aggregate measurement arithmetic."""
import unittest
from run_joint import abba_batches, aggregate, MATRIX, cached_readback_after

class Plans(unittest.TestCase):
 def test_100_each(self):
  seq=list(abba_batches(100,10))
  self.assertEqual(len(seq),200); self.assertEqual(seq.count(0),100); self.assertEqual(seq.count(1),100)
  self.assertEqual(seq[:40],[0]*10+[1]*20+[0]*10)
 def test_awkward_block(self):
  for n,b in ((1,1),(3,2),(100,13),(101,7)):
   seq=list(abba_batches(n,b));self.assertEqual(seq.count(0),n);self.assertEqual(seq.count(1),n)
 def test_readback_policies(self):
  self.assertEqual([cached_readback_after(k,2700) for k in range(1,7)],[2.7]*6)
  self.assertEqual([cached_readback_after(k,250) for k in range(1,7)],[2.7,.25,1,2.7,.25,2.7])
 def test_comparable(self):
  self.assertEqual(MATRIX["dual"][1],(0,0,0,0,0,0,0))
  self.assertEqual(MATRIX["dual"][2],(1,0,0,0,0,0,0))
  self.assertEqual(MATRIX["fifo"][2],(1,0,1,0,0,0,0))
  self.assertEqual(MATRIX["bundle"][2],(1,0,0,1,0,0,0))
 def test_v3_matrix(self):
  ref=(1,2,1,1,0,0,0);new=(1,3,1,1,1,1,40)
  for k in ("v3_single","v3_dual","v3_bidi","v3_mixed"):self.assertEqual(MATRIX[k][1:],(ref,new))
  for k in ("v3_single_off","v3_bidi_off"):self.assertEqual(MATRIX[k][1:],((0,0,0,0,0,0,0),new))
  for k in ("v3_bidi_gate","v3_wake","v3_feedback","v3_fast"):self.assertEqual(sum(a!=b for a,b in zip(*MATRIX[k][1:])),1)
 def test_aggregate_bidi(self):
  row=dict(pages=4,host_wall_us=1200,cases=[dict(case={"us":1000,"joint_us":1050},workers=[{"first_us":500},{"first_us":700}],mix=None),dict(case={"us":950,"joint_us":970},workers=[{"first_us":550},{"first_us":650}],mix=None)],
    delta=[{k:1 for k in ("tx","retries","rto1","rtobulk","data_tx","acquired","overlap","interleave","pressure","bundle_tx","bundle_tail","fifo_turns","fifo_reordered","fifo_deferred","drops")} for _ in (0,1)],
    cpu=[dict(valid=True,total_delta=2000,idle_delta=1500,owner_delta=100,wifi_delta=300) for _ in (0,1)],
    after=[dict(net={k:10 for k in ("int_free","int_low","int_large","psram_free","psram_low","psram_large")}) for _ in (0,1)])
  out=aggregate([row],"bidi")
  self.assertEqual(out["pages"],4);self.assertEqual(out["frames"],2)
  self.assertEqual(out["scope_local_max"]["mean_us"],1000)
  self.assertEqual(out["host_observed_wall"]["mean_us"],1200)
  self.assertEqual(out["cpu"][0]["nonidle_pct"],25.0)

if __name__=="__main__":unittest.main()
