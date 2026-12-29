#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of NativeRamBlock attachment and the direct-mode write latch.

Build the patched members and headers against a fallible store. Compare attachment
with the source header from work/UniXNU/drivers/RamBlock or OPD2515_RAMBLOCK_DIR.
Without a checkout only the replacement lists are checked.
"""
from __future__ import annotations

import ast
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD_DRIVERS_PY = ROOT / "board/opd2515/scripts/build-opd2515-drivers.py"
PACKAGE = ROOT / "board/opd2515/package"
RAMBLOCK = Path(os.environ.get("OPD2515_RAMBLOCK_DIR", ROOT / "work/UniXNU/drivers/RamBlock"))


def ram_block_patches(name: str = "ram_block_patches") -> list[tuple[str, str]]:
    for node in ast.parse(BUILD_DRIVERS_PY.read_text(encoding="utf-8")).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == name:
            return ast.literal_eval(node.value)
    raise AssertionError(f"build-opd2515-drivers.py has no {name}")


def cut(text: str, start: str, end: str, keep_end: bool) -> str:
    i = text.index(start)
    j = text.index(end, i)
    return text[i : j + (len(end) if keep_end else 0)]


class RamBlockLatchTests(unittest.TestCase):
    def test_every_entry_uses_the_logged_latch(self) -> None:
        new = "\n".join(b for _, b in ram_block_patches())
        self.assertEqual(new.count("latchWrites("), 4)  # its definition, the flush, the write and the bitmap path
        self.assertNotIn("__atomic_store_n(&directFailed", new)

    def test_open_uses_the_stage(self) -> None:
        new = "\n".join(b for _, b in ram_block_patches())
        self.assertIn("overlayBits, discardRequested(), stage)", new)
        self.assertIn("if (stage) memset(stage, 0, persist::kBlock);", new)
        self.assertIn("    uint8_t block[kBlock];", dict(ram_block_patches("persist_overlay_patches")))

    def test_open_and_write_latch_on_the_patched_source(self) -> None:
        source = RAMBLOCK / "NativeRamBlock.cpp"
        if not source.is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        text = source.read_text(encoding="utf-8")
        for old, new in ram_block_patches():
            self.assertEqual(text.count(old), 1, f"anchor not unique: {old[:60]!r}")
            text = text.replace(old, new, 1)
        self.assertNotIn("__atomic_store_n(&directFailed", text)
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            for name, patches in (("DirectDisk.h", "direct_disk_patches"), ("PersistOverlay.h", "persist_overlay_patches")):
                header = (RAMBLOCK / name).read_text(encoding="utf-8")
                for old, new in ram_block_patches(patches):
                    self.assertEqual(header.count(old), 1, f"anchor not unique: {old[:60]!r}")
                    header = header.replace(old, new, 1)
                (tmp / name).write_text(header, encoding="utf-8")
            shutil.copyfile(RAMBLOCK / "PersistOverlay.h", tmp / "original_overlay.h")
            (tmp / "ram_block_open.inc").write_text(
                cut(text, "        persist::Open result =", "        native_data_persist_header =", False),
                encoding="utf-8",
            )
            (tmp / "ram_block_members.inc").write_text(
                cut(text, "  struct StoreOps {", "  static void flushTimer(", False)
                + cut(text, "  struct BitCommit {", "\n  };\n", True),
                encoding="utf-8",
            )
            (tmp / "ram_block_direct.inc").write_text(
                cut(text, "IOReturn NativeRamBlock::directReadWrite(", "\n}\n", True), encoding="utf-8"
            )
            exe = tmp / "ram_block_latch_host_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-O1", "-fsanitize=address,undefined", "-Wno-unused-function",
                 "-Wno-pointer-bool-conversion", "-Wno-tautological-pointer-compare", "-Wno-address",
                 "-I", td, "-I", str(RAMBLOCK), "-I", str(PACKAGE),
                 str(ROOT / "tests/ram_block_latch_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            print(run.stdout.strip(), build.stderr.strip(), file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
