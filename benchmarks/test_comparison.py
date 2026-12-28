#!/usr/bin/env python3
"""Synthetic integration tests for common-probe comparison and build identity."""
import hashlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from build_identity import SUITE_FILES
from test_benchmark import fixture, SOURCE

HERE = Path(__file__).resolve().parent
CANDIDATE = "b" * 40


def paired_fixture(folder, i, source, *, nonce=None, sdk=None, swapped=False):
    nonce = nonce or f"{i+1:032x}"
    candidate = source == CANDIDATE
    firmware = ("8" if candidate else "f") * 64
    apps = ("7", "9") if candidate else ("1", "2")
    sdk = sdk or "c" * 64
    def update(row, n):
        row.update(source=source, firmware=firmware, app=apps[n-1]*64, sdk=sdk)
    def rows_mutate(rows):
        for n, data in enumerate(rows, 1):
            for tag, row in data:
                if tag in {"READY", "BEGIN"}:
                    update(row, n)
                if tag in {"BEGIN", "END"}:
                    row["nonce"] = nonce
    def meta_mutate(meta):
        meta.update(nonce=nonce, expected_source=source)
        for n in (1, 2):
            update(meta["ready"][str(n)], n)
        for offset, key in enumerate(("started_at", "armed_at", "finished_at")):
            meta[key] = f"2026-12-29T00:00:{i*3+offset:02d}+00:00"
        if swapped:
            meta["physical"] = {"1": "B", "2": "A"}
    fixture(folder, modify=rows_mutate, meta_modify=meta_mutate)


class ComparisonTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def compare(self, variants, expected):
        pairs = []
        for i, (source, overrides) in enumerate(variants):
            folder = self.root / f"run{i}"
            paired_fixture(folder, i, source, **overrides)
            pairs.append(folder)
        argv = [sys.executable, str(HERE/"compare.py"), "--baseline", SOURCE,
                "--candidate", CANDIDATE, "--out", str(self.root/"comparison")]
        for i in range(0,len(pairs),2):
            argv += ["--pair", str(pairs[i]), str(pairs[i+1])]
        result = subprocess.run(argv,capture_output=True,text=True)
        self.assertEqual(result.returncode,expected,result.stdout+result.stderr)
        if expected == 0:
            self.assertTrue((self.root/"comparison/paired.csv").is_file())
            self.assertIn("+0.00", (self.root/"comparison/comparison.md").read_text())
        else:
            self.assertFalse((self.root/"comparison").exists())

    def test_valid_ab_ba(self):
        self.compare([(SOURCE,{}),(CANDIDATE,{}),(CANDIDATE,{}),(SOURCE,{})],0)

    def test_only_ab_rejected(self):
        self.compare([(SOURCE,{}),(CANDIDATE,{}),(SOURCE,{}),(CANDIDATE,{})],1)

    def test_dirty_sdk_difference_rejected(self):
        self.compare([(SOURCE,{}),(CANDIDATE,{"sdk":"7"*64}),(CANDIDATE,{}),(SOURCE,{})],1)

    def test_swapped_pair_rejected(self):
        self.compare([(SOURCE,{}),(CANDIDATE,{"swapped":True}),(CANDIDATE,{}),(SOURCE,{})],1)

    def test_reused_nonce_rejected(self):
        self.compare([(SOURCE,{}),(CANDIDATE,{}),(CANDIDATE,{"nonce":"1".zfill(32)}),(SOURCE,{})],1)


class IdentityTests(unittest.TestCase):
    def test_actual_hash_entrypoint(self):
        def git(root, *args):
            subprocess.run(["git","-C",str(root),*args],check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            source=root/"source"; source.mkdir()
            sdk=root/"sdk"; sdk.mkdir()
            suite=source/"benchmarks"
            for f in SUITE_FILES:
                target=suite/f
                target.parent.mkdir(parents=True,exist_ok=True)
                shutil.copyfile(HERE/f,target)
            (source/"firmware").mkdir()
            fw=source/"firmware/module.c";fw.write_text("int source;\n")
            sdkfile=sdk/"driver.c";sdkfile.write_text("int sdk;\n")
            for repo in (source,sdk):
                git(repo,"init","-q");git(repo,"add",".")
                git(repo,"-c","user.name=Fixture","-c","user.email=fixture@example.invalid","commit","-qm","fixture")
            config=root/"sdkconfig";config.write_text("CONFIG_A=y\n")
            out=root/"identity.h"
            command=[sys.executable,str(HERE/"build_identity.py"),"--source",str(source),
                     "--suite",str(suite),"--sdk",str(sdk),"--sdkconfig",str(config),
                     "--out",str(out),"--mode","network"]
            def build():
                subprocess.run(command,check=True,capture_output=True,text=True)
                return {a[1]:a[2].strip('"') for line in out.read_text().splitlines()
                        if (a:=line.split())[:1] == ["#define"]}
            a=build()
            self.assertEqual(a,build())
            self.assertEqual(a["BENCH_SDKCONFIG_HASH"],hashlib.sha256(config.read_bytes()).hexdigest())
            sdkfile.write_text("int sdk_changed;\n")
            b=build();self.assertNotEqual(a["BENCH_SDK_HASH"],b["BENCH_SDK_HASH"])
            self.assertEqual(a["BENCH_SOURCE"],b["BENCH_SOURCE"])
            fw.write_text("int source_changed;\n")
            c=build();self.assertNotEqual(b["BENCH_FIRMWARE_HASH"],c["BENCH_FIRMWARE_HASH"])
            (suite/"c61/main/pair.h").write_text("SYNTHETIC_PRIVATE_PLACEHOLDER")
            self.assertEqual(c,build())  # private header is not included/exported
            config.write_text("CONFIG_A=n\n")
            d=build();self.assertNotEqual(c["BENCH_SDKCONFIG_HASH"],d["BENCH_SDKCONFIG_HASH"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
