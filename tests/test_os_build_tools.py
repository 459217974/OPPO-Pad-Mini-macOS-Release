#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""scripts/check_kext_symbols.py on made-up kernel collections, and scripts/os_build_pins.py on this repository."""
from __future__ import annotations

import contextlib
import io
import json
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_kext_symbols as cks  # noqa: E402
import os_build_pins as pins  # noqa: E402

BASE = [f"_kpi_{i}" for i in range(4000)]


def macho(defined: list[str], undefined: list[str], base: int = 0) -> bytes:
    """A Mach-O with only a symbol table; offsets count from the start of the file that holds it at `base`."""
    strings, table = bytearray(b"\0"), bytearray()
    for names, kind in ((defined, 0x0F), (undefined, 0x01), (["_debugger_entry"], 0x24)):
        for n in names:
            table += struct.pack("<IBBHQ", len(strings), kind, 0, 0, 0)
            strings += n.encode() + b"\0"
    count = len(table) // 16
    head = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0, 2, 1, 24, 0, 0)
    symoff = base + len(head) + 24
    return head + struct.pack("<6I", 2, 24, symoff, count, symoff + len(table), len(strings)) + bytes(table) + bytes(strings)


def collection(entries: dict[str, tuple[list[str], list[str]]]) -> bytes:
    commands = []
    size = 32 + sum(32 + (len(n) + 8 & ~7) for n in entries)
    blob = bytearray()
    for name, (defined, undefined) in entries.items():
        while (size + len(blob)) % 8:
            blob += b"\0"
        at = size + len(blob)
        blob += macho(defined, undefined, at)
        text = name.encode().ljust(len(name) + 8 & ~7, b"\0")
        commands.append(struct.pack("<IIQQII", 0x80000035, 32 + len(text), 0, at, 32, 0) + text)
    head = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0, 12, len(commands), sum(map(len, commands)), 0, 0)
    return head + b"".join(commands) + bytes(blob)


class KextSymbolTests(unittest.TestCase):
    def run_tool(self, target: dict) -> tuple[int, dict, str]:
        current = {"com.apple.kernel": (BASE + ["_only_apple"], []), "root": (["_r"], ["_kpi_1", "_only_apple", "_l"]),
                   "lib": (["_l"], ["_kpi_2"]), "unrelated": ([], ["_only_apple"])}
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            (d / "kernel").write_bytes(macho(BASE, []))
            (d / "profile.toml").write_text('["kernel"."prelink"]\n"roots" = ["root", "codeless", "!skipped"]\n')
            (d / "a").write_bytes(collection(current))
            (d / "b").write_bytes(collection(target))
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                rc = cks.main(["--kernel", str(d / "kernel"), "--profile", str(d / "profile.toml"), "--current", str(d / "a"),
                               "--target", str(d / "b"), "--json", str(d / "o.json")])
            return rc, json.loads((d / "o.json").read_text()) if (d / "o.json").is_file() else {}, out.getvalue()

    def test_new_gap_of_a_dependency_is_found(self) -> None:
        rc, rep, out = self.run_tool({
            "com.apple.kernel": (BASE + ["_only_apple", "_new_kpi", "_new_unused"], []),
            "root": (["_r"], ["_only_apple", "_l"]), "lib": (["_l"], ["_new_kpi"]), "unrelated": ([], ["_new_unused"])})
        self.assertEqual(rc, 1, out)
        self.assertEqual(rep, {"new_gaps": {"_new_kpi": ["lib"]}, "known_gaps": {"_only_apple": ["root"]}, "roots_gone": []})

    def test_no_new_gap(self) -> None:
        rc, rep, out = self.run_tool({"com.apple.kernel": (BASE + ["_only_apple"], []), "lib": (["_l"], [])})
        self.assertEqual((rc, rep["new_gaps"], rep["roots_gone"]), (0, {}, ["root"]), out)

    def test_a_kernel_without_names_is_refused(self) -> None:
        rc, _, out = self.run_tool({"com.apple.kernel": (BASE[:10], []), "root": ([], [])})
        self.assertEqual(rc, 2)
        self.assertIn("no full symbol table", out)


class PinTests(unittest.TestCase):
    @unittest.skipUnless((ROOT / ".git").exists(), "the inventory lists files through git")
    def test_every_use_of_the_build_is_listed_and_copies_agree(self) -> None:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = pins.main(["--check"])
        self.assertEqual(rc, 0, out.getvalue())

    def test_a_missing_file_or_pin_of_the_other_build_is_found(self) -> None:
        self.assertEqual(pins.other_builds(), ["26C91"])
        self.assertEqual(pins.other_build_problems("26C91"), [])
        self.assertIn("BUILDS has no 10A1", pins.other_build_problems("10A1")[0])

    def test_both_builds_patch_the_same_places(self) -> None:
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
        old = [f.split(",") for f in board["payload"]["text_fixups"]]
        new = [f.split(",") for f in board["os_overrides"]["macos-27.3.1-26C91"]["payload"]["text_fixups"]]
        self.assertEqual([(f[0], len(f[2]), len(f[3])) for f in old], [(f[0], len(f[2]), len(f[3])) for f in new])
        self.assertEqual(len({(f[0], f[1]) for f in new}), len(new))

    def test_comments_do_not_count_as_uses(self) -> None:
        for rel, text in (("a.cpp", "int a; // 10A1\n/* x\n 10A1 */\n"), ("a.py", "x = 1  # 10A1\n# 10A1\n"), ("a.patch", "+# 10A1\n")):
            with self.subTest(rel):
                plain = pins.without_comments(rel, text)
                self.assertNotIn("10A1", plain)
                self.assertEqual(plain.count("\n"), text.count("\n"))
        for rel, text in (("a.cpp", 'char *u = "https://host/10A1";'), ("a.py", 'x = "10A1"'), ("a.patch", '+#define B "10A1"')):
            with self.subTest(rel):
                self.assertIn("10A1", pins.without_comments(rel, text))


if __name__ == "__main__":
    unittest.main()
