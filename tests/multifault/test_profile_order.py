"""Host-only quiescent profile dependency; no device access."""
import unittest
from run_joint import Runner, NEW, OFF, REFERENCE

class Fake:
    configure=Runner.configure
    def __init__(self, profile, fail_at=0):
        self.profile=profile; self.commands=[]; self.fail_at=fail_at
    def _configure_once(self, profile):
        self.commands.append(profile)
        if len(self.commands)==self.fail_at:
            raise RuntimeError("simulated tagged confirmation failure")
        self.profile=profile

class ProfileOrder(unittest.TestCase):
    def test_disable_early_before_fifo(self):
        f=Fake(NEW); f.configure(OFF)
        self.assertEqual(f.commands,[NEW[:4]+(0,)+NEW[5:],OFF])
        self.assertEqual(f.profile,OFF)
    def test_enable(self):
        f=Fake(OFF); f.configure(NEW)
        self.assertEqual(f.commands,[NEW])
    def test_keep_fifo(self):
        f=Fake(NEW); f.configure(REFERENCE)
        self.assertEqual(f.commands,[REFERENCE])
    def test_first_step_failure(self):
        f=Fake(NEW,1)
        with self.assertRaises(RuntimeError):f.configure(OFF)
        self.assertEqual(len(f.commands),1)
        self.assertEqual(f.profile,NEW)
    def test_second_step_failure(self):
        f=Fake(NEW,2)
        with self.assertRaises(RuntimeError):f.configure(OFF)
        self.assertEqual(len(f.commands),2)
        self.assertEqual(f.profile,NEW[:4]+(0,)+NEW[5:])
    def test_same(self):
        f=Fake(OFF); f.configure(OFF); self.assertFalse(f.commands)
    def test_initial(self):
        f=Fake(None); f.configure(OFF); self.assertEqual(f.commands,[OFF])
if __name__=='__main__':unittest.main()
