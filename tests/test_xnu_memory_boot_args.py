#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Checks of the opd_ssbs kernel boot argument."""

from __future__ import annotations

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XNU = ROOT / "board/opd2515/patches/xnu"
SSBS = XNU / "0049-opd2515-user-ssbs.patch"


def added(patch: Path, path: str) -> str:
    """The lines the patch adds to one file."""
    section = patch.read_text(encoding="utf-8").split(f"diff --git a/{path} b/{path}\n")[1].split("\ndiff --git ")[0]
    return "\n".join(l[1:] for l in section.splitlines() if l.startswith("+") and not l.startswith("+++"))


class Wiring(unittest.TestCase):
    def test_defaults_do_not_change_behaviour(self) -> None:
        self.assertIn('TUNABLE_WRITEABLE(int, opd_ssbs, "opd_ssbs", 0);', added(SSBS, "osfmk/arm64/status.c"))
        for name in ("board.toml", "configs/unixnu.toml.template"):
            text = (ROOT / "board/opd2515" / name).read_text(encoding="utf-8")
            self.assertNotRegex(text, r"opd_ssbs=1")

    def test_ssbs_stays_off_in_the_kernel_and_without_the_feature(self) -> None:
        text = SSBS.read_text(encoding="utf-8").split("diff --git", 1)[1]
        self.assertNotIn("HAS_ARM_FEAT_SSBS2", text)
        status = added(SSBS, "osfmk/arm64/status.c")
        self.assertIn("(opd_ssbs == 1 && gARM_FEAT_SSBS) ? PSR64_SSBS_64 : 0", status)
        self.assertEqual(status.count("user64_initial_cpsr()"), 2)


if __name__ == "__main__":
    unittest.main()
