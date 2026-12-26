#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The mask of the panel's corners and front camera: panel_mask.py, the header made by it, and the driver's own code around a loss of power."""
from __future__ import annotations

import hashlib
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"
MASK = runpy.run_path(str(ROOT / "board/opd2515/scripts/panel_mask.py"))


class PanelMaskTests(unittest.TestCase):
    def test_same_code_as_coloros(self) -> None:
        # Independent reference: ColorOS 17.0.2.300 RcMaskEncodeImage on the
        # fitted 1680x2520 A8 mask, four 420 px slices. No vendor assets needed.
        offsets, words = MASK["encode_panel"]()
        self.assertEqual(offsets, [0, 242, 355, 468, 710, 954, 956, 958])
        self.assertEqual(len(words), 1202)
        data = struct.pack("<1202Q", *words)
        self.assertEqual(hashlib.sha256(data).hexdigest(),
                         "e34f2c58d3a3c94162a214066a7f99e85575a5ec3c7353dabcddb531495113e7")

    def test_packed_words_unpack(self) -> None:
        words = MASK["encode_panel"]()[1]
        stream = sum(word << (32 * i) for i, word in enumerate(MASK["pack"](words)))
        self.assertEqual([(stream >> (36 * i)) & (1 << 36) - 1 for i in range(len(words))], words)

    def test_header_is_current(self) -> None:
        text = MASK["HEADER"].read_text(encoding="ascii")
        self.assertEqual(text, MASK["header"]())
        self.assertEqual(int(re.search(r"kStream\[(\d+)\]", text)[1]) * 4, 5412)

    def test_direct_scanout_ends_without_power(self) -> None:
        probe = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")

        def cut(start: str) -> str:
            self.assertEqual(probe.count(start), 1, start)
            i = probe.index(start)
            return probe[i : probe.index("\n}\n", i) + 3]

        driver = [cut(f"{name}(void) {{\n") for name in
                  ("void opd2515_dpu_direct_undo", "static void reopenLocked", "static void builtLocked")]
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "panel_mask_driver.inc").write_text("\n".join(driver), encoding="utf-8")
            exe = Path(td) / "panel_mask_driver_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-O1", "-fsanitize=address,undefined", "-DPANEL_MASK_DRIVER",
                 "-I", td, "-I", str(PACKAGE), str(ROOT / "tests/panel_mask_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
