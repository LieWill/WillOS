#!/usr/bin/env python3
"""Synthetic tests of public compatibility sync and privacy boundaries."""
from contextlib import redirect_stdout, redirect_stderr
import io
import os
import shutil
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import sync_legacy


class ConfigTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.config = self.root / "config"
        for group in ("profiles", "partitions", "templates", "kconfig", "local"):
            (self.config/group).mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        self.write("config/kconfig/firmware/Kconfig", "config WILL_SAMPLE\n    bool\n    default n\n")
        self.write("firmware/Kconfig", 'rsource "../config/kconfig/firmware/Kconfig"\n')
        self.write("config/profiles/firmware/sdkconfig.defaults", "CONFIG_WILL_SAMPLE=y\n")
        self.write("firmware/sdkconfig.defaults", "CONFIG_WILL_SAMPLE=y\n")
        self.mock = patch.multiple(sync_legacy, ROOT=self.root, CONFIG=self.config)
        self.mock.start()

    def tearDown(self):
        self.mock.stop()
        self.tmp.cleanup()

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data, encoding="utf-8")

    def validate(self, sync=False):
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            return sync_legacy.validate(sync)

    def test_clean(self):
        self.assertEqual(self.validate(), 0)

    def test_sync_public_only(self):
        self.write("config/profiles/firmware/sdkconfig.defaults", "# CONFIG_WILL_SAMPLE is not set\n")
        self.write("config/local/firmware/secret.h", "synthetic-private")
        self.write("config/templates/firmware/main/pair.h", "synthetic-private")
        self.write("config/profiles/firmware/sdkconfig", "synthetic-generated")
        self.write("firmware/main/pair.h", "existing-private")
        self.assertEqual(self.validate(), 1)
        self.assertEqual(self.validate(True), 0)
        self.assertEqual((self.root/"firmware/sdkconfig.defaults").read_text(),
                         "# CONFIG_WILL_SAMPLE is not set\n")
        self.assertEqual((self.root/"firmware/main/pair.h").read_text(), "existing-private")
        self.assertFalse((self.root/"firmware/sdkconfig").exists())
        self.assertFalse((self.root/"firmware/secret.h").exists())

    def test_duplicate_symbol(self):
        self.write("config/kconfig/firmware/Kconfig", "config WILL_SAMPLE\nconfig WILL_SAMPLE\n")
        self.assertEqual(self.validate(), 1)

    def test_unknown_preset_symbol(self):
        self.write("config/profiles/firmware/sdkconfig.defaults", "CONFIG_WILL_UNKNOWN=y\n")
        self.assertEqual(self.validate(True), 1)

    def test_no_write_through_symlink(self):
        private = self.config/"local/private"
        private.write_text("synthetic-private")
        dst = self.root/"firmware/sdkconfig.defaults"
        dst.unlink()
        try:
            dst.symlink_to(private)
        except OSError as exc:
            self.skipTest(f"symlinks unavailable: {exc}")
        self.assertEqual(self.validate(True), 1)
        self.assertEqual(private.read_text(), "synthetic-private")


class ConfigAliasTests(unittest.TestCase):
    def test_cmake_resolves_aliases_and_preserves_order(self):
        cmake = os.environ.get("WILL_TEST_CMAKE") or shutil.which("cmake")
        if not cmake:
            self.skipTest("CMake is not available outside the build environment")
        root = Path(__file__).resolve().parent.parent
        project = root / "firmware"
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            path = work / "check.cmake"
            custom = work / "custom.defaults"
            custom.write_text("CONFIG_TEST_ONLY=y\n")
            path.write_text(f'''include("{(root/"config/project.cmake").as_posix()}")
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.cluster;{custom.as_posix()}")
will_project_config()
file(WRITE "{(work/"resolved").as_posix()}" "${{SDKCONFIG_DEFAULTS}}")
''')
            subprocess.run([cmake, "-P", str(path)], cwd=project, check=True)
            self.assertEqual((work/"resolved").read_text().split(";"), [
                (root/"config/profiles/firmware/sdkconfig.defaults").as_posix(),
                (root/"config/profiles/firmware/sdkconfig.cluster").as_posix(),
                custom.as_posix(),
            ])


if __name__ == "__main__":
    unittest.main()
