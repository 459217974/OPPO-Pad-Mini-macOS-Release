#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The RC panel mask of Opd2515DpuProbe.cpp after the display lost its power: the driver's own code on a model of the registers."""
from __future__ import annotations

from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"


class PanelMaskRebuildTests(unittest.TestCase):
    def test_driver_code_on_register_model(self) -> None:
        probe = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")

        def span(start: str, end: str) -> str:
            self.assertEqual(probe.count(start), 1, start)
            i = probe.index(start)
            j = probe.index(end, i)
            return probe[i : j + len(end)]

        def function(head: str) -> str:
            return span(head, "\n}\n")

        def up_to_init_panel_mask_end(text: str) -> str:
            text = text[: -len("\nbool pipesToPanel(bool waitFlush) {")]
            self.assertIn("\nvoid initPanelMask() {\n", text)
            end = text.rindex("\n}\n") + len("\n}\n")
            # Between the two functions only blank lines and comments.
            self.assertTrue(all(not line.strip() or line.startswith("//") for line in text[end:].splitlines()), text[end:])
            return text[:end]

        parts = [
            span("static volatile uint32_t gFlipHold", "MdssUse() : Use(gMdss) {}\n};\n"),
            # From the shape's header to the end of initPanelMask(), the last function before pipesToPanel() and its comment.
            up_to_init_panel_mask_end(span('#include "Opd2515PanelMask.h"', "\nbool pipesToPanel(bool waitFlush) {")),
            span("// ---- Colour temperature", "\n    return true;\n}\n"),
            function("int opd2515_dpu_power_save(void) {"),
            function("static int powerBackLocked(uint32_t *bankWords) {"),
        ]
        # The driver's barrier is an arm64 instruction; on the host a compiler barrier keeps the order of the model's accesses.
        source = "\n".join(parts).replace('__asm__ volatile("dsb sy" ::: "memory");', '__asm__ volatile("" ::: "memory");')
        cxx = "/usr/bin/clang++" if Path("/usr/bin/clang++").is_file() else shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            runpy.run_path(str(PACKAGE / "panel_mask.py"))["write_header"](Path(td) / "Opd2515PanelMask.h")
            (Path(td) / "panel_mask_rebuild.inc").write_text(source, encoding="utf-8")
            exe = Path(td) / "panel_mask_rebuild_host_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=address,undefined",
                 "-I", td, "-I", str(PACKAGE), str(ROOT / "tests/panel_mask_rebuild_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
