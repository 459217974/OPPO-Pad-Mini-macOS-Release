#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The mask of the panel's corners and front camera: panel_mask.py and the header made by it."""
from __future__ import annotations

import hashlib
from pathlib import Path
import re
import runpy
import struct
import unittest

ROOT = Path(__file__).resolve().parents[1]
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


if __name__ == "__main__":
    unittest.main()
