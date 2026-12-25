#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Runs tools/tablet/install-opd-display-override.sh in a temporary folder."""

import os
import shutil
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

    def state(self, suffix: str) -> Path:
        return self.root / "Library/Application Support/org.unixnu.opd-display-override" / (self.installed.name + suffix)

    def run_script(self, *args: str, functions: str = "") -> subprocess.CompletedProcess:
        # The script reads BASH_ENV first, so functions defined there take the place of commands.
        # sync writes out every disk of the computer that runs the tests, which takes seconds.
        with tempfile.NamedTemporaryFile("w", suffix=".sh") as bash_env:
            bash_env.write("sync() { :; }\n" + functions)
            bash_env.flush()
            env = dict(os.environ, OPD_OVERRIDE_ROOT=str(self.root), BASH_ENV=bash_env.name)
            return subprocess.run(["/bin/bash", str(SCRIPT), *args], env=env, capture_output=True, text=True,
                                  start_new_session=True)

    def run_stopped(self, step: int, *args: str) -> bool:
        """Kills the script as it starts its nth command that changes files. True when it finished before that."""
        with tempfile.TemporaryDirectory() as tmp:
            count = Path(tmp) / "count"
            count.write_text("0\n")
            # start_new_session gives the script its own process group, and "kill 0" reaches only that group.
            functions = (f'step() {{ local n; read -r n < "{count}"; n=$((n + 1)); echo "$n" > "{count}"; '
                         f'[ "$n" -lt {step} ] || kill -KILL 0; }}\n')
            for name in ("mkdir", "mktemp", "cp", "chmod", "mv", "rm", "rmdir"):
                functions += f'{name}() {{ step; command {name} "$@"; }}\n'
            r = self.run_script(*args, functions=functions)
        self.assertIn(r.returncode, (0, -9), r.stdout + r.stderr)
        return r.returncode == 0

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

    def test_older_version_is_replaced_and_leaves_nothing(self) -> None:
        before = self.paths()
        self.ok()
        self.installed.write_bytes(b"older version")
        self.state(".installed").write_bytes(b"older version")
        self.assertIn("版本不同", self.ok("--status"))
        self.ok()
        self.assertEqual(self.installed.read_bytes(), SOURCE)
        self.assertFalse(self.state(".before").exists())
        self.ok("--uninstall")
        self.assertEqual(self.paths(), before)

    def test_older_version_can_be_uninstalled(self) -> None:
        before = self.paths()
        self.ok()
        self.installed.write_bytes(b"older version")
        self.state(".installed").write_bytes(b"older version")
        self.ok("--uninstall")
        self.assertEqual(self.paths(), before)

    def check_stopped(self, original: bytes | None, first: list[str], then_install: bool, step: int) -> bool:
        with tempfile.TemporaryDirectory() as tmp:
            self.root = Path(tmp)
            (self.root / "Library/Application Support").mkdir(parents=True)
            self.installed = self.root / "Library/Displays/Contents/Resources/Overrides" / NAME
            if original is not None:
                self.installed.parent.mkdir(parents=True)
                self.installed.write_bytes(original)
            before = self.paths()
            if first:
                self.ok()
            finished = self.run_stopped(step, *first)
            # The file SkyLight reads is complete at every moment.
            found = self.installed.read_bytes() if self.installed.exists() else None
            self.assertIn(found, (SOURCE, original))
            if then_install:
                self.ok()
                self.assertEqual(self.installed.read_bytes(), SOURCE)
            self.ok("--uninstall")
            self.assertEqual(self.paths(), before)
            if original is not None:
                self.assertEqual(self.installed.read_bytes(), original)
            return finished

    def test_stop_at_any_command_can_be_repeated(self) -> None:
        for original in (None, b"other"):
            for first in ([], ["--uninstall"]):
                for then_install in (True, False):
                    step, finished = 0, False
                    while not finished:
                        step += 1
                        self.assertLess(step, 60)
                        with self.subTest(original=original, first=first, then_install=then_install, step=step):
                            finished = self.check_stopped(original, first, then_install, step)

    def test_failed_write_keeps_the_original(self) -> None:
        self.installed.parent.mkdir(parents=True)
        self.installed.write_bytes(b"other")
        before = self.paths()
        self.assertNotEqual(self.run_script(functions="mv() { return 1; }\n").returncode, 0)
        self.assertEqual(self.installed.read_bytes(), b"other")
        self.assertEqual(self.paths(), before)

    def test_file_of_another_program_stays(self) -> None:
        self.installed.parent.mkdir(parents=True)
        self.installed.write_bytes(b"other")
        self.assertIn("不需要卸载", self.ok("--uninstall", "--force"))
        self.assertEqual(self.installed.read_bytes(), b"other")

    def test_unknown_argument_changes_nothing(self) -> None:
        before = self.paths()
        self.assertNotEqual(self.run_script("--remove").returncode, 0)
        self.assertEqual(self.paths(), before)


if __name__ == "__main__":
    unittest.main()
