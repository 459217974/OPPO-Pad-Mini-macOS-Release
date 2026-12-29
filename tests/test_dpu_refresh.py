#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the refresh worker with a deterministic ONCE timer and interleaved input."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
PACKAGE = TESTS.parent / "board/opd2515/package"


class RefreshTimer(unittest.TestCase):
    def test_worker(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        probe = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")
        self.assertRegex(probe, r"thread_call_allocate_with_options\(refreshWork,[^;]*THREAD_CALL_OPTIONS_ONCE\)")
        # A pending request can be treated as immediate only with a single timer writer.
        self.assertEqual(len(re.findall(r"thread_call_enter\w*delayed\w*\(\s*gRefreshCall\b", probe)), 1)
        test = (TESTS / "dpu_refresh_host_test.cpp").read_text(encoding="utf-8")
        for slot, signature in (
            ("REFRESH_KICK", "void kickRefresh()"),
            ("REFRESH_INPUTS", "opd2515_refresh::Inputs refreshInputs()"),
            ("REFRESH_ACTIVITY", "void opd2515_dpu_refresh_activity(void)"),
            ("REFRESH_WORK", "void refreshWork(thread_call_param_t, thread_call_param_t)"),
        ):
            start = signature + " {"
            self.assertEqual(probe.count(start), 1, signature)
            self.assertEqual(test.count(slot), 1, slot)
            pos = probe.index(start)
            test = test.replace(slot, probe[pos:probe.index("\n}", pos) + 2])

        with tempfile.TemporaryDirectory() as tmp:
            src, out = Path(tmp) / "refresh.cpp", Path(tmp) / "refresh"
            src.write_text(test, encoding="utf-8")
            build = subprocess.run(
                [cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-I", str(PACKAGE), str(src), "-o", str(out)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(out)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
