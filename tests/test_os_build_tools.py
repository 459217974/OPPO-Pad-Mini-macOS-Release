#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""scripts/check_kext_symbols.py on made-up kernel collections, scripts/os_build_pins.py on this repository, and the
prelink roots of the macOS 27.3.1 profile."""
from __future__ import annotations

import contextlib
import io
import json
import os
import re
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest.mock import patch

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


def patched_file(patch: str, path: str) -> tuple[str, int]:
    """The text a new-file diff in `patch` creates at `path`, and the line count its hunk header states."""
    lines = patch.splitlines()
    start = lines.index(f"+++ b/{path}")
    count = int(re.fullmatch(r"@@ -0,0 \+1,(\d+) @@", lines[start + 1])[1])
    body = []
    for line in lines[start + 2:]:
        if not line.startswith("+"):
            break
        body.append(line[1:])
    return "\n".join(body) + "\n", count


class PrelinkRootTests(unittest.TestCase):
    """XnuPrelink takes only the roots and their dependencies from Apple's kernel collection. The system volume's
    copies of these kexts are codeless, so a kext left out of the roots cannot be loaded at all."""

    PROFILE = "profiles/os/macos-27.3.1-26C91/profile.toml"
    # The kernel file systems behind mount_smbfs, automountd, mount_tmpfs and ISO/UDF disk images, FSKit's kernel half
    # (lifs), and USB serial and USB Ethernet adapters. All of them are in Apple's 26C91 mac17j collection.
    # IOSerialFamily and usb.cdc would come in as dependencies anyway, but XnuPrelink keeps the IOKit personalities of
    # roots only: IOSerialBSDClient makes the /dev nodes of a serial port, AppleUSBCDCCompositeDevice configures a
    # device whose bDeviceClass is 2.
    WANTED = {
        "com.apple.filesystems.lifs", "com.apple.filesystems.smbfs", "com.apple.filesystems.autofs",
        "com.apple.filesystems.tmpfs", "com.apple.driver.AppleBSDKextStarterTMPFS", "com.apple.filesystems.cd9660",
        "com.apple.filesystems.udf", "com.apple.driver.usb.serial", "com.apple.driver.usb.cdc.acm",
        "com.apple.iokit.IOSerialFamily", "com.apple.driver.usb.cdc",
        "com.apple.driver.usb.ethernet.asix", "com.apple.driver.usb.realtek8153patcher",
    }
    # Not in any 26C91 kernel collection: FAT, exFAT and NTFS mount through FSKit. A root that the collection lacks
    # stops XnuPrelink with "Missing prelink dependency".
    ABSENT = {"com.apple.filesystems.msdosfs", "com.apple.filesystems.exfat", "com.apple.filesystems.ntfs"}

    def setUp(self) -> None:
        patch = (ROOT / "board/opd2515/os-profiles/macos-27.3.1-26C91/unixnu.patch").read_text()
        self.text, self.count = patched_file(patch, self.PROFILE)
        self.roots = tomllib.loads(self.text)["kernel"]["prelink"]["roots"]

    def test_network_roots_are_present_once_per_profile(self) -> None:
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
        expected = {"com.apple.filesystems." + fs for fs in ("smbfs", "autofs", "webdav")}
        expected.update("com.apple.nke." + name for name in ("ppp", "l2tp", "pppoe"))
        release = board["os_overrides"]["macos-27.3.1-26C91"]
        for section, roots in ((board, []), (release, self.roots)):
            args = section["kernel"]["prelink"]["extra_args"]
            added = [args[i + 1] for i, arg in enumerate(args) if arg == "--root"]
            for name in expected:
                self.assertEqual((roots + added).count(name), 1, name)

    def test_hunk_header_counts_every_line(self) -> None:
        self.assertEqual(self.count, self.text.count("\n"))

    def test_file_systems_and_usb_adapters_are_roots(self) -> None:
        self.assertEqual(self.WANTED - set(self.roots), set())

    def test_no_root_is_missing_from_apples_collection(self) -> None:
        self.assertEqual(self.ABSENT & {r.lstrip("!") for r in self.roots}, set())

    def test_roots_are_listed_once(self) -> None:
        self.assertEqual(len(self.roots), len(set(self.roots)))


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

    def test_override_in_calling_shell_does_not_replace_default_build_pins(self) -> None:
        with patch.dict(os.environ, {"OPD_OS_BUILD": "26C91"}):
            self.assertEqual(pins.disagreements(pins.build()), [])
            self.assertEqual(os.environ["OPD_OS_BUILD"], "26C91")

    def test_override_kernelcache_must_match_the_driver_build(self) -> None:
        response = json.dumps([{}, {}, "0" * 64])
        with patch.object(pins, "tracked", return_value=[]), patch.object(pins.subprocess, "run") as run:
            run.return_value.returncode = 0
            run.return_value.stdout = response
            problems = pins.other_build_problems("26C91")
        self.assertTrue(any("different kernelcache for 26C91" in p for p in problems), problems)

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
