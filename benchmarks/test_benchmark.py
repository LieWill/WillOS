#!/usr/bin/env python3
"""Synthetic tests for v2 protocol, serial arming, and real report CLI; no board."""
import copy
import hashlib
import json
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace

import capture
import report
from bench_protocol import FIELDS, LINK_PROFILE

HERE = Path(__file__).resolve().parent
SOURCE = "a" * 40
NONCE = "b" * 32


def ready(n, mode="network"):
    return dict(node=n, version=2, idf="v6.1.1-dirty", source=SOURCE, sdk="c"*64,
                sdkconfig="d"*64, suite="e"*64, firmware="f"*64,
                app=str(n)*64, count=200, warm=3, moves=100,
                cold=5 if mode == "full" else 0, mode=mode, channel=6, master=1, frame=1470)


def row_for(tag, **kwargs):
    row = {k: 0 for k in FIELDS[tag].split()}
    row.update(kwargs)
    assert set(row) == set(FIELDS[tag].split())
    return row


def line(tag, row):
    return ("BENCH_" + tag + " " + " ".join(f"{k}={row[k]}" for k in FIELDS[tag].split()) + "\n")


def records(n, mode, nonce=NONCE, profile=None, ready_record=True):
    p = profile or ready(n, mode)
    rows = [("READY", p), ("READY", p)] if ready_record else []
    rows += [("BEGIN", dict(p, nonce=nonce)), ("LINK", dict(node=n, **LINK_PROFILE))]
    if mode == "full" and n == 1:
        for case in ("cold", "reopen"):
            for i in range(5):
                values = dict(node=n, case=case, i=i, open_us=100, verify_us=20, map_us=2)
                if case == "cold":
                    values.update(pulls=9, radio_us=100, wait_us=60, erase_us=30, write_us=25,
                                  commit_us=10, pipeline=1, bounce=65536, sectors=16, internal=65536)
                rows.append(("STAGE", row_for("STAGE", **values)))
    rows.append(("TOTAL", row_for("TOTAL", node=n, tx=1800, rx=1790, cb_rate24=1800,
                                  min_heap=100, largest=90, min_psram=100, stack=60,
                                  loader_stack=40 if n == 1 else 0, feedback_matched=6,
                                  feedback_late=3, feedback_late_ack=1, feedback_late_window=2,
                                  credit_timing=1, avoid_tracking=1)))
    cases = report.CASES if mode == "full" else report.NETWORK_CASES
    for (node, case, size), (count, ops) in cases.items():
        if node == n:
            for i in range(count):
                rows.append(("SAMPLE", row_for("SAMPLE", node=node, case=case, bytes=size,
                                               ops=ops, i=i, us=(100+i)*ops)))
    rows.append(("END", dict(node=n, nonce=nonce, status="PASS", reason=0)))
    return rows


def emit(rows):
    return "".join(line(tag, row) for tag, row in rows)


def fixture(folder, mode="network", modify=None, meta_modify=None):
    folder.mkdir()
    rows = [records(n, mode) for n in (1, 2)]
    if modify:
        modify(rows)
    for n in (1, 2):
        (folder / f"node{n}.log").write_text(emit(rows[n-1]), encoding="utf-8")
    meta = {
        "schema_version": 2, "nonce": NONCE, "expected_source": SOURCE, "mode": mode,
        "physical": {"1": "A", "2": "B"}, "ready": {str(n): ready(n, mode) for n in (1, 2)},
        "started_at": "2026-12-29T00:00:00+00:00", "armed_at": "2026-12-29T00:00:01+00:00",
        "finished_at": "2026-12-29T00:00:02+00:00", "ports": {"1": "TEST1", "2": "TEST2"},
        "baud": 115200, "timeout_seconds": 10, "reset": False, "usb_reset": False,
        "run": True, "allow_flash": mode == "full", "nodes": {"1": {"status": "pass"}, "2": {"status": "pass"}},
        "error": None, "logs_sha256": {str(n): hashlib.sha256((folder/f"node{n}.log").read_bytes()).hexdigest()
                                       for n in (1, 2)},
    }
    if meta_modify:
        meta_modify(meta)
    (folder / "capture.json").write_text(json.dumps(meta), encoding="utf-8")


def field_change(tag, field, value, role=0):
    def mutate(rows):
        for t, row in rows[role]:
            if t == tag:
                row[field] = value
                return
        raise ValueError(tag)
    return mutate


class ReportTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.folder = Path(self.tmp.name) / "capture"

    def tearDown(self):
        self.tmp.cleanup()

    def cli(self, expected):
        result = subprocess.run([sys.executable, str(HERE/"report.py"), str(self.folder)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        self.assertEqual((self.folder/"report.md").exists(), expected == 0)
        return result

    def test_full(self):
        fixture(self.folder, mode="full")
        self.cli(0)
        cfg = json.loads((self.folder/"profile.json").read_text())
        self.assertEqual(cfg["link"]["control_phy"], 24)
        self.assertEqual(cfg["nonce"], NONCE)
        self.assertEqual(len((self.folder/"samples.csv").read_text().splitlines()), 1216)
        self.assertEqual(len((self.folder/"stages.csv").read_text().splitlines()), 11)

    def test_network(self):
        fixture(self.folder)
        self.cli(0)
        self.assertEqual(len((self.folder/"samples.csv").read_text().splitlines()), 1201)
        self.assertEqual(len((self.folder/"stages.csv").read_text().splitlines()), 1)

    @staticmethod
    def dma_rows(rows, *, enabled=True, transferred=49152):
        at = next(i for i, (t, _) in enumerate(rows[0]) if t == "TOTAL")
        for i in range(5):
            values = dict(node=1, i=i, configured=int(enabled))
            if enabled:
                values.update(eligible=int(bool(transferred)), submitted=int(bool(transferred)),
                              completed=int(bool(transferred)), bytes=transferred,
                              fallback_bytes=65536-transferred)
            rows[0].insert(at+i, ("DMA", row_for("DMA", **values)))

    def test_dma_legacy_unknown(self):
        fixture(self.folder, mode="full")
        self.cli(0)
        self.assertIsNone(json.loads((self.folder/"profile.json").read_text())["wcode_dma_configured"])

    def test_dma_enabled(self):
        fixture(self.folder, mode="full", modify=self.dma_rows)
        self.cli(0)
        self.assertTrue(json.loads((self.folder/"profile.json").read_text())["wcode_dma_configured"])
        self.assertEqual(len((self.folder/"dma.csv").read_text().splitlines()), 6)

    def test_dma_cpu_fallback_is_valid(self):
        fixture(self.folder, mode="full", modify=lambda rows: self.dma_rows(rows, transferred=0))
        self.cli(0)

    def test_dma_disabled(self):
        fixture(self.folder, mode="full", modify=lambda rows: self.dma_rows(rows, enabled=False))
        self.cli(0)
        self.assertFalse(json.loads((self.folder/"profile.json").read_text())["wcode_dma_configured"])

    def test_dma_partial_records_fail(self):
        def change(rows):
            self.dma_rows(rows)
            del rows[0][next(i for i, (t, _) in enumerate(rows[0]) if t == "DMA")]
        fixture(self.folder, mode="full", modify=change)
        self.cli(1)

    def test_dma_unfinished_fails(self):
        def change(rows):
            self.dma_rows(rows)
            field_change("DMA", "completed", 0)(rows)
        fixture(self.folder, mode="full", modify=change)
        self.cli(1)

    def test_dma_wrong_bytes_fail(self):
        def change(rows):
            self.dma_rows(rows)
            field_change("DMA", "bytes", 65536)(rows)
        fixture(self.folder, mode="full", modify=change)
        self.cli(1)

    def test_dma_disabled_activity_fails(self):
        def change(rows):
            self.dma_rows(rows, enabled=False)
            field_change("DMA", "submitted", 1)(rows)
        fixture(self.folder, mode="full", modify=change)
        self.cli(1)

    def test_dma_outside_full_fails(self):
        fixture(self.folder, modify=self.dma_rows)
        self.cli(1)

    def test_no_capture(self):
        fixture(self.folder)
        (self.folder/"capture.json").unlink()
        self.cli(1)

    def test_wrong_nonce(self):
        fixture(self.folder, modify=field_change("BEGIN", "nonce", "8"*32))
        self.cli(1)

    def test_wrong_end_nonce(self):
        fixture(self.folder, modify=field_change("END", "nonce", "8"*32))
        self.cli(1)

    def test_wrong_negotiated_frame(self):
        fixture(self.folder, modify=field_change("LINK", "frame", 250))
        self.cli(1)

    def test_non24_callback(self):
        fixture(self.folder, modify=field_change("TOTAL", "cb_rate6", 1))
        self.cli(1)

    def test_unknown_callback(self):
        fixture(self.folder, modify=field_change("TOTAL", "cb_rate_unknown", 1))
        self.cli(1)

    def test_missing_callback(self):
        fixture(self.folder, modify=field_change("TOTAL", "cb_rate24", 1799))
        self.cli(1)

    def test_pending_callback(self):
        fixture(self.folder, modify=field_change("TOTAL", "pending", 1))
        self.cli(1)

    def test_phy_drain(self):
        fixture(self.folder, modify=field_change("TOTAL", "phy_drain_busy", 1))
        self.cli(1)

    def test_zero_tx(self):
        fixture(self.folder, modify=field_change("TOTAL", "tx", 0))
        self.cli(1)

    def test_wrong_feedback_late(self):
        fixture(self.folder, modify=field_change("TOTAL", "feedback_late", 6))
        self.cli(1)

    def test_missing_capture_hash(self):
        fixture(self.folder, meta_modify=lambda x: x.pop("logs_sha256"))
        self.cli(1)

    def test_log_tampered(self):
        fixture(self.folder)
        with (self.folder/"node1.log").open("a") as out:
            out.write("injected after capture\n")
        self.cli(1)

    def test_mixed_build(self):
        fixture(self.folder, modify=field_change("BEGIN", "firmware", "8"*64, 1))
        self.cli(1)

    def test_expected_source(self):
        fixture(self.folder, meta_modify=lambda x: x.update(expected_source="b"*40))
        self.cli(1)

    def test_duplicate_sample(self):
        def change(rows):
            i = next(i for i, (t, _) in enumerate(rows[0]) if t == "SAMPLE")
            rows[0].insert(i, copy.deepcopy(rows[0][i]))
        fixture(self.folder, modify=change)
        self.cli(1)

    def test_missing_sample(self):
        def change(rows):
            i = next(i for i, (t, _) in enumerate(rows[0]) if t == "SAMPLE")
            del rows[0][i]
        fixture(self.folder, modify=change)
        self.cli(1)

    def test_missing_link(self):
        def change(rows):
            rows[0][:] = [(t, r) for t, r in rows[0] if t != "LINK"]
        fixture(self.folder, modify=change)
        self.cli(1)

    def test_unrecorded_stage(self):
        fixture(self.folder, mode="full", modify=field_change("STAGE", "pulls", 0))
        self.cli(1)

    def test_wrong_cold_pull_count(self):
        fixture(self.folder, mode="full", modify=field_change("STAGE", "pulls", 8))
        self.cli(1)

    def test_failed_retries_can_exceed_successful_tx(self):
        fixture(self.folder, modify=field_change("TOTAL", "retries", 1801))
        self.cli(0)

    def test_v1_rejected(self):
        fixture(self.folder, meta_modify=lambda x: x.update(schema_version=1))
        self.cli(1)

    def test_false_permission(self):
        fixture(self.folder, mode="full", meta_modify=lambda x: x.update(allow_flash=False))
        self.cli(1)

    def test_same_app(self):
        fixture(self.folder, meta_modify=lambda x: x["ready"]["2"].update(app="1"*64))
        self.cli(1)


class FakeSerialError(Exception):
    pass


class FakeSerial:
    """A complete in-memory surrogate. No pyserial or hardware involved."""
    def __init__(self, profiles):
        self.profiles = profiles
        self.devices = []

    def Serial(self, **kwargs):
        device = self.Device(self)
        self.devices.append(device)
        return device

    SerialException = FakeSerialError

    class Device:
        def __init__(self, parent):
            self.parent = parent
            self.data = bytearray()
            self.lock = threading.Lock()
            self.writes = []
            self.port = None

        def open(self):
            self.n = int(self.port[-1])
            p = self.parent.profiles.get(self.n)
            if p:
                self.data.extend(emit([("READY", p), ("READY", p)]).encode("ascii"))

        @property
        def in_waiting(self):
            with self.lock:
                return len(self.data)

        def read(self, n):
            with self.lock:
                value = bytes(self.data[:n])
                del self.data[:n]
            if not value:
                time.sleep(.005)
            return value

        def write(self, data):
            self.writes.append(data)
            cmd, nonce = data.decode("ascii").strip().split(" ")
            assert cmd == "RUN"
            p = self.parent.profiles[self.n]
            with self.lock:
                self.data.extend(emit(records(self.n, p["mode"], nonce, p, False)).encode("ascii"))
            return len(data)

        def flush(self):
            pass

        def close(self):
            pass


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.folder = Path(self.tmp.name) / "capture"
        self.args = SimpleNamespace(out=str(self.folder), port1="TEST1", port2="TEST2",
                                    physical1="A", physical2="B", expect_source=SOURCE,
                                    mode="network", run=True, allow_flash=False,
                                    baud=115200, timeout=.75, reset=False, usb_reset=False)

    def tearDown(self):
        self.tmp.cleanup()

    def test_two_ready_one_shared_run(self):
        serial = FakeSerial({1: ready(1), 2: ready(2)})
        self.assertEqual(capture.capture(self.args, serial), 0)
        self.assertEqual(len(serial.devices[0].writes), 1)
        self.assertEqual(serial.devices[0].writes, serial.devices[1].writes)
        report.summarize(self.folder)
        self.assertTrue((self.folder/"report.md").exists())

    def test_missing_ready_never_arms(self):
        serial = FakeSerial({1: ready(1)})
        self.assertEqual(capture.capture(self.args, serial), 1)
        self.assertTrue(all(not d.writes for d in serial.devices))

    def test_wrong_mode_never_arms(self):
        serial = FakeSerial({1: ready(1), 2: ready(2, "full")})
        self.assertEqual(capture.capture(self.args, serial), 1)
        self.assertTrue(all(not d.writes for d in serial.devices))

    def test_wrong_build_never_arms(self):
        p = ready(2)
        p["sdkconfig"] = "8"*64
        serial = FakeSerial({1: ready(1), 2: p})
        self.assertEqual(capture.capture(self.args, serial), 1)
        self.assertTrue(all(not d.writes for d in serial.devices))

    def test_missing_manual_run_flag(self):
        argv = ["--port1", "TEST1", "--port2", "TEST2", "--physical1", "A",
                "--physical2", "B", "--expect-source", SOURCE, "--mode", "network",
                "--timeout", "1", "--out", str(self.folder)]
        with self.assertRaises(SystemExit):
            capture.parse_args(argv)
        self.assertFalse(self.folder.exists())


if __name__ == "__main__":
    unittest.main()
