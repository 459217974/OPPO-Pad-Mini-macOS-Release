#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of the system volume name "Macintosh HD": scripts/root_volname_pin.py, the pins in
board/opd2515/package/Opd2515RootVolname.h, and the driver that hands the named block to APFS.

A small APFS container is built in memory: several checkpoint superblocks (one with a bad checksum), an object map with
an index node, and old, current and not yet committed copies of the volume superblock. The kernel side runs in
tests/root_volname_host_test.cpp on the parts of Opd2515RootWindows.cpp that this test cuts out of the driver source.
"""
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"
BLOCK = 4096
VOL_UUID = "5D539B86-239C-47DB-AF3B-814AC7D54482"


def load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


pin = load("root_volname_pin", ROOT / "scripts/root_volname_pin.py")


def sealed(block: bytearray) -> bytearray:
    struct.pack_into("<Q", block, 0, pin.fletcher64(bytes(block)))
    return block


def obj(oid: int, xid: int, kind: int) -> bytearray:
    b = bytearray(BLOCK)
    struct.pack_into("<QQII", b, 8, oid, xid, kind, 0)
    return b


def nxsb(xid: int, omap: int, fs_oids: list[int]) -> bytearray:
    b = obj(1, xid, 0x80000001)
    b[0x20:0x24] = b"NXSB"
    struct.pack_into("<IQ", b, 0x24, BLOCK, 64)
    struct.pack_into("<IIQQ", b, 0x68, 4, 0, 1, 40)  # descriptor area: blocks 1..4
    struct.pack_into("<Q", b, 0xA0, omap)
    struct.pack_into("<I", b, 0xB4, 100)
    for i, oid in enumerate(fs_oids):
        struct.pack_into("<Q", b, 0xB8 + 8 * i, oid)
    return sealed(b)


def node(paddr: int, level: int, root: bool, rows: list[tuple[tuple[int, int], bytes]]) -> bytearray:
    b = obj(paddr, 1, 0x40000002 if root else 0x40000003)
    flags = 4 | (1 if root else 0) | (2 if level == 0 else 0)
    toc_len = 4 * len(rows)
    struct.pack_into("<HHIHH", b, 0x20, flags, level, len(rows), 0, toc_len)
    keys = 0x38 + toc_len
    end = BLOCK - (40 if root else 0)
    for i, ((oid, xid), value) in enumerate(rows):
        k, v = 16 * i, 16 * (i + 1)
        struct.pack_into("<HH", b, 0x38 + 4 * i, k, v)
        struct.pack_into("<QQ", b, keys + k, oid, xid)
        b[end - v : end - v + len(value)] = value
    return sealed(b)


def apsb(xid: int, vol_uuid: str, name: str) -> bytearray:
    b = obj(1026, xid, 0x0000000D)
    b[0x20:0x24] = b"APSB"
    b[0xF0:0x100] = uuid.UUID(vol_uuid).bytes
    b[0x2C0 : 0x2C0 + len(name)] = name.encode()
    for i in range(0x400, BLOCK, 8):  # the rest of a real superblock: trees, counters, times
        struct.pack_into("<Q", b, i, (i * 2654435761 + xid) & 0xFFFFFFFFFFFFFFFF)
    return sealed(b)


def container() -> bytearray:
    blocks = {
        0: nxsb(1, 10, [1026, 1027]),
        1: nxsb(5, 10, [1026, 1027]),
        2: nxsb(7, 12, [1026, 1027]),  # the newest valid checkpoint
        3: bytearray(nxsb(9, 30, [1026])),
        12: obj(12, 7, 0x4000000B),
        13: node(13, 1, True, [((0, 0), struct.pack("<Q", 14))]),
        14: node(14, 0, False, [
            ((1026, 3), struct.pack("<IIQ", 0, BLOCK, 20)),
            ((1026, 6), struct.pack("<IIQ", 0, BLOCK, 21)),
            ((1026, 8), struct.pack("<IIQ", 0, BLOCK, 22)),
            ((1027, 6), struct.pack("<IIQ", 0, BLOCK, 23)),
        ]),
        20: apsb(3, VOL_UUID, "old"),
        21: apsb(6, VOL_UUID, "FizzSeedUpdate26C5035r.arm64eSystemCryptex"),
        22: apsb(8, VOL_UUID, "after the checkpoint"),
        23: apsb(6, "8954AB8F-1EC7-4520-B41C-D1739B3E5597", "other volume"),
    }
    blocks[3][0] ^= 1  # bad checksum: never chosen although its transaction is newer
    struct.pack_into("<Q", blocks[12], 0x30, 13)
    sealed(blocks[12])
    img = bytearray(64 * BLOCK)
    for n, b in blocks.items():
        img[n * BLOCK : (n + 1) * BLOCK] = b
    return img


def reader(img: bytes):
    return lambda n: bytes(img[n * BLOCK : (n + 1) * BLOCK])


class Fletcher(unittest.TestCase):
    def test_values(self) -> None:
        # The same values are checked against Opd2515RootVolname.h in tests/root_volname_host_test.cpp.
        self.assertEqual(pin.fletcher64(bytes((i * 7 + 3) & 0xFF for i in range(BLOCK))), 0x5693EE3FF7A83BE8)
        self.assertEqual(pin.fletcher64(bytes(BLOCK)), 0xFFFFFFFFFFFFFFFF)

    def test_renamed_block(self) -> None:
        blk = bytes(apsb(6, VOL_UUID, "FizzSeedUpdate26C5035r.arm64eSystemCryptex"))
        out = pin.renamed(blk)
        self.assertTrue(pin.checksum_ok(out))
        self.assertEqual(out[0x2C0 : 0x2C0 + 13], b"Macintosh HD\0")
        self.assertEqual(out[0x2C0 + 12 : 0x3C0], bytes(256 - 12))
        changed = {i for i in range(BLOCK) if out[i] != blk[i]}
        self.assertTrue(changed <= set(range(8)) | set(range(0x2C0, 0x3C0)))
        with self.assertRaises(pin.PinError):
            pin.renamed(blk, "x" * 256)


class VolumeSuperblock(unittest.TestCase):
    def test_newest_checkpoint_and_mapping(self) -> None:
        got = pin.find_volume_superblock(reader(container()), VOL_UUID.lower())
        img = container()
        self.assertEqual(got["block"], 21)
        self.assertEqual(got["name"], "FizzSeedUpdate26C5035r.arm64eSystemCryptex")
        self.assertEqual((got["checkpoint_xid"], got["volume_xid"]), (7, 6))
        self.assertEqual(got["sha256"], hashlib.sha256(img[21 * BLOCK : 22 * BLOCK]).hexdigest())

    def test_refusals(self) -> None:
        img = container()
        with self.assertRaisesRegex(pin.PinError, "not in the newest checkpoint"):
            pin.find_volume_superblock(reader(img), "00000000-0000-0000-0000-000000000001")
        bad = bytearray(img)
        bad[14 * BLOCK + 100] ^= 1
        with self.assertRaisesRegex(pin.PinError, "bad checksum"):
            pin.find_volume_superblock(reader(bad), VOL_UUID)
        bad = bytearray(img)
        bad[21 * BLOCK + 0x500] ^= 1
        with self.assertRaisesRegex(pin.PinError, "no valid volume superblock"):
            pin.find_volume_superblock(reader(bad), VOL_UUID)
        with self.assertRaisesRegex(pin.PinError, "no APFS container"):
            pin.find_volume_superblock(reader(bytes(64 * BLOCK)), VOL_UUID)


class HeaderPins(unittest.TestCase):
    text = (ROOT / "board/opd2515/package/Opd2515RootVolname.h").read_text(encoding="utf-8")

    def test_pins_belong_to_pinned_systemos_windows(self) -> None:
        pins = pin.header_pins(self.text)
        windows = pin.systemos_pins()
        self.assertTrue(pins)
        for p in pins:
            # A build may have no pin (it keeps Apple's name); every pin belongs to a build that is pinned.
            self.assertIn(p["build"], windows)
            w = windows[p["build"]]
            self.assertEqual(p["image_sha256"], w["image_sha256"])
            self.assertLess(p["block"], w["blocks"])
            self.assertEqual(w["image_bytes"], w["blocks"] * BLOCK)

    def test_header_is_as_the_script_writes_it(self) -> None:
        pins = pin.header_pins(self.text)
        block = pin.PIN_BLOCK.search(self.text).group(2)
        self.assertEqual(block, pin.render_pins(pins))
        self.assertIn('constexpr char kName[] = "Macintosh HD";', self.text)
        self.assertIn("constexpr uint32_t kNameOffset = 0x2C0;", self.text)
        self.assertIn('constexpr char kWindow[] = "SystemOS";', self.text)

    def test_write_and_check_from_an_image(self) -> None:
        img = bytes(container())
        image_sha = hashlib.sha256(img).hexdigest()
        windows = {"T1": {"name": "SystemOS", "image_sha256": image_sha, "image_bytes": len(img), "blocks": 64,
                          "volume_uuid": VOL_UUID}}
        with tempfile.TemporaryDirectory() as td:
            raw = Path(td) / "systemos.raw"
            raw.write_bytes(img)
            header = Path(td) / "pins.h"
            header.write_text(self.text, encoding="utf-8")
            out = io.StringIO()
            with mock.patch.object(pin, "systemos_pins", return_value=windows), contextlib.redirect_stdout(out), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(pin.main([str(raw), "--raw", "--header", str(header), "--check-header"]), 1)
                self.assertEqual(pin.main([str(raw), "--raw", "--header", str(header), "--write-header"]), 0)
                self.assertEqual(pin.main([str(raw), "--raw", "--header", str(header), "--check-header"]), 0)
                self.assertEqual(pin.main([str(raw), "--header", str(header)]), 1)  # no SHNGROOT header
            written = pin.header_pins(header.read_text(encoding="utf-8"))
            self.assertEqual([p["build"] for p in written], ["26C5035r", "T1"])
            self.assertEqual(written[1], {"build": "T1", "image_sha256": image_sha, "block": 21,
                                          "sha256": hashlib.sha256(img[21 * BLOCK : 22 * BLOCK]).hexdigest()})
            self.assertEqual(written[0], pin.header_pins(self.text)[0])
            self.assertIn("build=T1 block=21 ", out.getvalue())
            # An image that no build pins gets no pin.
            with mock.patch.object(pin, "systemos_pins", return_value={}), contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(pin.main([str(raw), "--raw", "--header", str(header)]), 1)


def cut(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i : text.index(end, i)]


class Driver(unittest.TestCase):
    source = (PACKAGE / "Opd2515RootWindows.cpp").read_text(encoding="utf-8")

    def test_switch_is_off_by_default(self) -> None:
        # Off until root-volname=1: the global starts at 0 and only the boot argument sets it.
        text = self.source
        self.assertIn("volatile uint32_t opd2515_root_volname = 0;", text)
        self.assertEqual(text.count("__atomic_store_n(&opd2515_root_volname,"), 1)
        self.assertIn("__atomic_store_n(&opd2515_root_volname, 1u,", text)
        board = (ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8")
        self.assertNotIn("root-volname", board)

    def test_switch_is_read_before_the_windows_are_configured(self) -> None:
        text = self.source
        boot = text.index('PE_parse_boot_argn("root-volname"')
        self.assertLess(boot, text.index("window->configure(&gUfsRootSource"))
        # Windows that were left out are counted only once configure() and start() succeeded.
        configured = text.index('IOLog("OPD2515-RootWindows: configured %s')
        self.assertLess(configured, text.index("__atomic_fetch_add(&opd2515_root_volname_off"))
        self.assertLess(configured, text.index("__atomic_fetch_add(&opd2515_root_volname_windows"))
        self.assertIn('#include "Opd2515RootVolname.h"', text)
        hwmon = (PACKAGE / "Opd2515HwMon.cpp").read_text(encoding="utf-8")
        self.assertIn('"root_volname_status"', hwmon)
        build = (ROOT / "board/opd2515/scripts/build-opd2515-drivers.py").read_text(encoding="utf-8")
        self.assertIn("KITS / 'Opd2515RootVolname.h'", build)

    def test_reads_on_the_driver_source(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        text = self.source
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            (tmp / "root_volname_apply.inc").write_text(
                cut(text, "// The pin's block, read and checked", "}  // namespace\n"), encoding="utf-8")
            (tmp / "root_volname_read.inc").write_text(
                cut(text, "IOReturn Opd2515RootWindow::readVerified(", "IOReturn Opd2515RootWindow::doAsyncReadWrite("),
                encoding="utf-8")
            (tmp / "root_volname_choose.inc").write_text(
                cut(text, "    volnamePin = opd_volname::pinFor(", "\n\n"),
                encoding="utf-8")
            (tmp / "root_volname_bootarg.inc").write_text(
                cut(text, "        uint32_t volname = 0;", "\n\n"), encoding="utf-8")
            (tmp / "root_volname_format.inc").write_text(
                cut(text, "void opd2515_root_volname_format(char *buf, uint32_t cap)\n{", "int native_ufs_block_authenticates("), encoding="utf-8")
            exe = tmp / "root_volname_host_test"
            built = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O1", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-I", td, "-I", str(PACKAGE),
                 str(ROOT / "tests/root_volname_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            print(run.stdout.strip(), file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
