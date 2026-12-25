#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of how the system volume is read (kern.opd2515.root_read), on the source the kernel is built from.

Cuts the partition reader, the threads and the request path out of Opd2515RootWindows.cpp and runs them in
tests/root_read_host_test.cpp, with VrootTableCache.h, against a disk in memory that can fail and be altered.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"
SOURCE = PACKAGE / "Opd2515RootWindows.cpp"


def cut(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i : text.index(end, i)]


class RootReadTests(unittest.TestCase):
    def test_limits_follow_the_buffers(self) -> None:
        text = SOURCE.read_text(encoding="utf-8")
        self.assertIn("uint32_t gRootRead = 0;", text)
        self.assertIn("uint32_t gRootMax = kChunk;", text)
        self.assertIn("setProperty(kIOMaximumByteCountReadKey, static_cast<uint64_t>(pieceBytes), 64);", text)
        self.assertIn("setProperty(kIOMaximumBlockCountReadKey, static_cast<uint64_t>(pieceBytes / 512), 64);", text)
        self.assertLess(text.index("        rootReadBoot();"), text.index("window->configure("))

    def test_requests_on_the_driver_source(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        text = SOURCE.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            (tmp / "root_read_types.inc").write_text(
                cut(text, "constexpr uint64_t kBlock = 4096;", "constexpr size_t kDigestBytes")
                + cut(text, "struct UfsPartitionSource {", "static uint64_t rootNowMs()")
                + cut(text, "// `together`: with several commands", "static VrootShared *gVrootShared")
                + cut(text, "struct VrootWindowOps {", "}  // namespace\n"),
                encoding="utf-8",
            )
            (tmp / "root_read_members.inc").write_text(
                cut(text, "bool Opd2515RootWindow::allocPool(", "void Opd2515RootWindow::free()"), encoding="utf-8"
            )
            for name, sanitizer in (("address", "address,undefined"), ("thread", "thread")):
                exe = tmp / f"root_read_host_test_{name}"
                built = subprocess.run(
                    [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O1", "-g", f"-fsanitize={sanitizer}",
                     "-I", td, "-I", str(PACKAGE), "-I", str(ROOT / "tests/host_shims"), str(ROOT / "tests/root_read_host_test.cpp"),
                     "-pthread", "-o", str(exe)],
                    capture_output=True, text=True,
                )
                self.assertEqual(built.returncode, 0, built.stderr)
                run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300,
                                     env={**os.environ, "TSAN_OPTIONS": "halt_on_error=1"})
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                print(name, run.stdout.strip(), file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
