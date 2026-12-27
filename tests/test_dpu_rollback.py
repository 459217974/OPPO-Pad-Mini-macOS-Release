#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""How direct scan-out of the panel ends, against a model of the pipes and of the display's SMMU bank: tests/dpu_rollback_host_test.cpp.

The code under test is cut out of board/opd2515/package/Opd2515DpuProbe.cpp, the source the kernel is built from.
"""

from __future__ import annotations

import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"


def cut(text: str, begin: str, end: str) -> str:
    """From the start of the line that holds `begin` up to `end`."""
    if text.count(begin) != 1:
        raise AssertionError(f"Opd2515DpuProbe.cpp: {begin!r} is not there exactly once")
    at = text.index(begin)
    return text[text.rfind("\n", 0, at) + 1 : text.index(end, at)]


class DpuRollbackTests(unittest.TestCase):
    def test_translation_ends_after_the_pipes_left(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        probe = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")
        test = (ROOT / "tests/dpu_rollback_host_test.cpp").read_text(encoding="utf-8")
        for name, text in {
            "DPU_ROLLBACK_PIPES\n": cut(probe, "void showPicture(uint32_t iova, uint32_t stride) {", "\nstatic volatile uint32_t gProbeBusy"),
            "DPU_ROLLBACK_UNDO\n": cut(probe, "void opd2515_dpu_direct_undo(void) {", "\nint opd2515_dpu_vblank_register("),
        }.items():
            self.assertEqual(test.count("\n" + name), 1, name)
            test = test.replace("\n" + name, "\n" + text)
        with tempfile.TemporaryDirectory() as folder:
            cpp, exe = pathlib.Path(folder) / "test.cpp", pathlib.Path(folder) / "test"
            cpp.write_text(test, encoding="utf-8")
            build = subprocess.run([cxx, "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall",
                                    "-Wextra", "-Wno-unused-function", "-I", str(PACKAGE), str(cpp), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
