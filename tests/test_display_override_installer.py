#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Runs tools/tablet/install-opd-display-override.sh in a temporary folder."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

TABLET = Path(__file__).resolve().parents[1] / "tools/tablet"
SCRIPT = TABLET / "install-opd-display-override.sh"
NAME = "DisplayVendorID-610/DisplayProductID-756e6b6e"
SOURCE = (TABLET / NAME).read_bytes()


class DisplayOverrideInstallerTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "Library/Application Support").mkdir(parents=True)
        self.installed = self.root / "Library/Displays/Contents/Resources/Overrides" / NAME

    def run_script(self, *args: str) -> subprocess.CompletedProcess:
        env = dict(os.environ, OPD_OVERRIDE_ROOT=str(self.root))
        return subprocess.run(["/bin/bash", str(SCRIPT), *args], env=env, capture_output=True, text=True)

    def ok(self, *args: str) -> str:
        r = self.run_script(*args)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def paths(self) -> list[str]:
        return sorted(str(p.relative_to(self.root)) for p in self.root.rglob("*"))

    def test_install_and_uninstall_leave_nothing(self) -> None:
        before = self.paths()
        self.ok()
        self.assertEqual(self.installed.read_bytes(), SOURCE)
        self.assertEqual(self.installed.stat().st_mode & 0o777, 0o644)
        self.assertIn("已安装", self.ok("--status"))
        self.assertIn("没有改动", self.ok())
        self.ok("--uninstall")
        self.assertEqual(self.paths(), before)
        self.assertIn("不需要卸载", self.ok("--uninstall"))

    def test_existing_file_comes_back(self) -> None:
        self.installed.parent.mkdir(parents=True)
        self.installed.write_bytes(b"other")
        other = self.installed.parent / "DisplayProductID-a050"
        other.write_bytes(b"unrelated")
        before = self.paths()
        self.ok()
        self.assertEqual(self.installed.read_bytes(), SOURCE)
        self.ok("--uninstall")
        self.assertEqual(self.installed.read_bytes(), b"other")
        self.assertEqual(self.paths(), before)

    def test_second_installation_keeps_the_first_backup(self) -> None:
        self.installed.parent.mkdir(parents=True)
        self.installed.write_bytes(b"first")
        self.ok()
        self.installed.write_bytes(b"second")
        self.ok()
        self.ok("--uninstall")
        self.assertEqual(self.installed.read_bytes(), b"first")

    def test_changed_file_is_removed_only_with_force(self) -> None:
        self.ok()
        self.installed.write_bytes(b"changed")
        self.assertNotEqual(self.run_script("--uninstall").returncode, 0)
        self.assertEqual(self.installed.read_bytes(), b"changed")
        self.ok("--uninstall", "--force")
        self.assertFalse(self.installed.exists())

    def test_unknown_argument_changes_nothing(self) -> None:
        before = self.paths()
        self.assertNotEqual(self.run_script("--remove").returncode, 0)
        self.assertEqual(self.paths(), before)


if __name__ == "__main__":
    unittest.main()
