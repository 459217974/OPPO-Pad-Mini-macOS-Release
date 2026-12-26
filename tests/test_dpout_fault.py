#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of what the external display shows after a run of SMMU faults, on the source the kernel is built from.

Cuts the fault handling and the flip of the external display out of Opd2515DpuProbe.cpp, and out of the nld_patches of
build-opd2515-drivers.py the choice between direct scan-out and copy that NativeLegacyDisplay makes. Both run in
tests/dpout_fault_host_test.cpp against a model of the pipe and of the SMMU's context bank.
"""
from __future__ import annotations

import ast
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD_DRIVERS_PY = ROOT / "board/opd2515/scripts/build-opd2515-drivers.py"
PACKAGE = ROOT / "board/opd2515/package"


def display_replacements() -> list[str]:
    for node in ast.parse(BUILD_DRIVERS_PY.read_text(encoding="utf-8")).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "nld_patches":
            return [new for _, new in ast.literal_eval(node.value)]
    raise AssertionError("build-opd2515-drivers.py has no nld_patches")


def cut(text: str, start: str, end: str, keep_end: bool = True) -> str:
    assert text.count(start) == 1, f"not unique: {start!r}"
    i = text.index(start)
    j = text.index(end, i)
    return text[i : j + (len(end) if keep_end else 0)]


class DpoutFaultTests(unittest.TestCase):
    def test_both_ways_to_direct_scanout_ask(self) -> None:
        new = display_replacements()
        stage = [t for t in new if "    void tryStageNext() {" in t]
        self.assertEqual(len(stage), 1)
        self.assertIn("|| !directOk())return;", stage[0])
        self.assertEqual("\n".join(new).count("directOk()"), 3)  # its definition, tryStageNext and kickOnce

    def test_external_display_after_a_run_of_faults(self) -> None:
        probe = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")
        display = "\n".join(display_replacements())
        parts = {
            "dpout_fault_driver.inc": cut(probe, "static volatile uint32_t gFaultKeep = 1u;", "gDpoFaults = {};")
            + "\n"
            + cut(probe, "static uint32_t faultMs(void) {", "bool opd2515_dpu_flip(uint32_t iova, uint32_t stride) {", False)
            + cut(probe, "bool opd2515_dpout_flip(uint32_t iova, uint32_t stride,\n", "int opd2515_dpout_register(", False),
            "dpout_fault_members.inc": cut(display, "    bool directOk() const {", "}\n")
            + cut(display, "    __attribute__((noinline)) void flipDpOut(", "\n    }"),
            "dpout_fault_boot.inc": cut(display, "            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);\n            const uint32_t full", "            return;\n"),
            "dpout_fault_choice.inc": cut(display, "        if(directOn && (dpout || ", ") {", True),
        }
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            for name, text in parts.items():
                (Path(td) / name).write_text(text, encoding="utf-8")
            exe = Path(td) / "dpout_fault_host_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-O1", "-fsanitize=address,undefined", "-Wno-unused-function",
                 "-I", td, "-I", str(PACKAGE), str(ROOT / "tests/dpout_fault_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
