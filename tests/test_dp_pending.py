#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay DisplayPort mode requests against the production publication and switch code."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"


def extract(source: str, pattern: str) -> str:
    matches = re.findall(pattern, source, re.MULTILINE)
    if len(matches) != 1:
        raise AssertionError(pattern)
    return matches[0] + "\n"


def function(source: str, signature: str) -> str:
    return extract(source, "^" + re.escape(signature) + r" \{[\s\S]*?^\}")


def production_snippets() -> dict:
    source = (PACKAGE / "Opd2515Dp.cpp").read_text(encoding="utf-8")
    submit = function(source, 'extern "C" int opd2515_dp_set_mode(uint32_t index)')
    fence = '__asm__ volatile("dmb ish" ::: "memory");'
    if submit.count(fence) != 1:
        raise AssertionError("expected one link snapshot fence")
    commit = "__atomic_compare_exchange_n("
    if submit.count(commit) != 1:
        raise AssertionError("expected one mode request commit")
    helpers = extract(source, r'^constexpr uint64_t kDpModeGenerationMask = [^;]+;')
    helpers += function(source, 'void invalidatePendingModeLocked()')
    altmode = extract(source, r'^extern "C" void opd2515_dp_on_altmode\([\s\S]*?^\}')
    return {
        "pending_field.inc": extract(source, r"^    volatile [^\n;]* +pendingEdidMode;"),
        "pending_init.inc": extract(source, r"^    gDp\.pendingEdidMode = [^\n;]*;"),
        "pending_switch.inc": helpers + function(source, "void publishLinkLocked(bool up, const char *why)") +
                              function(source, "void applyPendingModeSwitchLocked()") + altmode,
        "pending_submit.inc": submit.replace(fence, "snapshotFence();").replace(commit, "pendingCommit("),
    }


class DpPendingTests(unittest.TestCase):
    def test_mode_request_lifetime(self) -> None:
        snippets = production_snippets()
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx)
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in snippets.items():
                (Path(tmp) / name).write_text(text, encoding="utf-8")
            program = Path(tmp) / "dp_pending"
            subprocess.run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-I", tmp, "-I", str(PACKAGE), str(ROOT / "tests/dp_pending_host_test.cpp"),
                            "-o", str(program)], check=True)
            result = subprocess.run([str(program)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
