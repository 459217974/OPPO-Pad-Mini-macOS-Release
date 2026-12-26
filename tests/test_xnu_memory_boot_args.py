#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Checks of the opd_ssbs and opd_ish kernel boot arguments.

The command line scan that start.s runs with the MMU off is taken from patch 0050 as it is, assembled for the host and
run on real command lines (Apple Silicon hosts only). The other tests check that every place that sets the
shareability follows the one decision, because a mixture of the two could lose data.
"""

from __future__ import annotations

import ctypes
import platform
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XNU = ROOT / "board/opd2515/patches/xnu"
SSBS = XNU / "0049-opd2515-user-ssbs.patch"
ISH = XNU / "0050-opd2515-inner-shareable.patch"
LINE_LENGTH = 1024


def added(patch: Path, path: str) -> str:
    """The lines the patch adds to one file."""
    section = patch.read_text(encoding="utf-8").split(f"diff --git a/{path} b/{path}\n")[1].split("\ndiff --git ")[0]
    return "\n".join(l[1:] for l in section.splitlines() if l.startswith("+") and not l.startswith("+++"))


def scan_source() -> str:
    start = added(ISH, "osfmk/arm64/start.s")
    body = start[start.index("Lopd_ish_scan:"):start.index("Lopd_ish_done:") + len("Lopd_ish_done:")]
    return (
        "#define BA_CMDLINE 108\n.text\n.align 2\n.globl _scan\n_scan:\n"
        "\tstp x20, x27, [sp, #-16]!\n\tmov x20, x0\n" + body +
        "\n\tmov x0, x27\n\tldp x20, x27, [sp], #16\n\tret\n"
    )


class ShareabilityScan(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if platform.system() != "Darwin" or platform.machine() != "arm64":
            raise unittest.SkipTest("needs an Apple Silicon host to run the arm64 code")
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        source, library = Path(cls.dir.name) / "scan.S", Path(cls.dir.name) / "scan.dylib"
        source.write_text(scan_source(), encoding="utf-8")
        subprocess.run(["xcrun", "clang", "-arch", "arm64", "-dynamiclib", "-o", library, source], check=True,
                       stdin=subprocess.DEVNULL)
        cls.scan = ctypes.CDLL(str(library)).scan
        cls.scan.restype, cls.scan.argtypes = ctypes.c_uint64, [ctypes.c_void_p]

    def bit(self, line: bytes, after: bytes = b"") -> int:
        """What the scan leaves in x27 for a boot_args whose CommandLine is `line`, followed by `after`."""
        args = b"\xff" * 108 + line.ljust(LINE_LENGTH, b"\0") + after
        return self.scan(ctypes.create_string_buffer(args, len(args)))

    def test_exact_word_turns_it_on(self) -> None:
        for line in (b"opd_ish=1", b"opd_ish=1 debug=0x8", b"usbcon=1 opd_ish=1", b"a  opd_ish=1  b", b"x opd_ish=1 y=2",
                     b"opd_ish=0 opd_ish=1", b"opd_ opd_ish=1"):
            self.assertEqual(self.bit(line), 1 << 8, line)

    def test_anything_else_leaves_it_off(self) -> None:
        for line in (b"", b" ", b"opd_ish", b"opd_ish=", b"opd_ish=0", b"opd_ish=10", b"xopd_ish=1", b"-opd_ish=1",
                     b"opd_ish=1x", b"opd_opd_ish=1", b"OPD_ISH=1", b"usbcon=1 opd_ssbs=1"):
            self.assertEqual(self.bit(line), 0, line)

    def test_stops_at_the_end_of_the_line(self) -> None:
        self.assertEqual(self.bit(b"debug=1\0opd_ish=1"), 0)
        full = b"a" * LINE_LENGTH
        self.assertEqual(self.bit(full, b" opd_ish=1 "), 0)
        self.assertEqual(self.bit(b"a" * (LINE_LENGTH - 11) + b" opd_ish=1\0"), 1 << 8)


class Wiring(unittest.TestCase):
    def test_every_tcr_load_follows_the_choice(self) -> None:
        start = added(ISH, "osfmk/arm64/start.s")
        self.assertEqual(len(re.findall(r"^\tTCR_APPLY_NORMAL_SH_X1$", start, re.M)), 2)
        self.assertIn("orr\t\t$5, $5, x27", start)
        self.assertIn("arm_normal_sh == SH_INNER_MEMORY", added(ISH, "osfmk/arm/arm_init.c"))
        self.assertIn("#error", added(ISH, "osfmk/arm/pmap/pmap.c"))

    def test_defaults(self) -> None:
        # opd_ish stays Outer Shareable; opd_ssbs is on in the kernel, so neither needs a boot argument.
        self.assertIn("arm_normal_sh = 2;", added(ISH, "osfmk/arm/pmap/pmap.c"))
        self.assertIn('TUNABLE_WRITEABLE(int, opd_ssbs, "opd_ssbs", 1);', added(SSBS, "osfmk/arm64/status.c"))
        self.assertIn("default: on", SSBS.read_text(encoding="utf-8").splitlines()[0])
        for name in ("board.toml", "configs/unixnu.toml.template"):
            text = (ROOT / "board/opd2515" / name).read_text(encoding="utf-8")
            self.assertNotRegex(text, r"opd_(ssbs|ish)=\d")

    def test_ssbs_stays_off_in_the_kernel_and_without_the_feature(self) -> None:
        text = SSBS.read_text(encoding="utf-8").split("diff --git", 1)[1]
        self.assertNotIn("HAS_ARM_FEAT_SSBS2", text)
        status = added(SSBS, "osfmk/arm64/status.c")
        self.assertIn("(opd_ssbs == 1 && gARM_FEAT_SSBS) ? PSR64_SSBS_64 : 0", status)
        self.assertEqual(status.count("user64_initial_cpsr()"), 2)


if __name__ == "__main__":
    unittest.main()
