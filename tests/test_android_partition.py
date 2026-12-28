#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Round trips of scripts/android_partition.py on image files.

The tablet's side runs in a local shell with a file as the partition. blockdev, getprop, id and sync are stand-ins; the scripts
themselves are the ones sent to the tablet. The window is made and opened by the kernel's PersistOverlay.h when the
UniXNU checkout and a C++ compiler are there, otherwise by the layout written out in this file.
"""
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts/android_partition.py"
OVERLAY = ROOT / "work/UniXNU/drivers/RamBlock"
SHELLS = [s for s in ("bash", "dash", "ksh", "mksh") if shutil.which(s)]
spec = importlib.util.spec_from_file_location("android_partition", SCRIPT)
ap = importlib.util.module_from_spec(spec)
sys.modules["android_partition"] = ap
spec.loader.exec_module(ap)

B = 4096
FIRST, TAIL = 64, 16                    # a small partition: the window starts at block 64
PAGES = 2600                            # one bitmap block; test_window_at_its_real_place has two
USED = [0, 1, 2, 7, 8, 40, 41, 300, *range(1000, 1700), 2047, 2048, 2599]
DATA = FIRST + 2                        # the block of page 0


class Local(ap.Device):
    """Runs the tablet's scripts here. `fail_at`: the call that breaks off, as a pulled cable does."""

    def __init__(self, bin_dir: Path, shell: str = SHELLS[0]):
        super().__init__()
        self.bin_dir, self.shell, self.calls, self.fail_at, self.after_write = bin_dir, shell, [], None, None

    def argv(self, script: str) -> list[str]:
        return ["env", f"PATH={self.bin_dir}:{os.environ['PATH']}", self.shell, "-c", script]

    def run(self, script, *args, **kwargs):
        self.calls.append(script)
        if self.fail_at is not None and len(self.calls) >= self.fail_at:
            raise ap.Stop("线断了")
        out = super().run(script, *args, **kwargs)
        if self.after_write and " of=" in script:
            self.after_write()
        return out

    def writes(self) -> int:
        return sum(" of=" in script for script in self.calls)


class PartitionTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name).resolve()
        for name in ("bin", "by-name", "sys/sda16", "sys/sda17", "stage"):
            (self.tmp / name).mkdir(parents=True)
        self.disk, self.esp = self.tmp / "sda16", self.tmp / "sda17"
        self.blocks = DATA + PAGES + TAIL + 5
        # What an unused page holds is not zero on a real partition.
        self.disk.write_bytes(hashlib.sha256(b"old").digest() * (B // 32) * self.blocks)
        self.esp.write_bytes(self.fat(b"new"))
        for name, path in (("unixnu", self.disk), ("unixnu_esp", self.esp)):
            (self.tmp / "by-name" / name).symlink_to(path)
            (self.tmp / "sys" / path.name / "uevent").write_text(f"MAJOR=8\nDEVNAME={path.name}\nPARTNAME={name}\n")
        self.tool("blockdev", '[ "$1" = --getsize64 ] && exec wc -c < "$2"; echo "$1" >> ' + f"{self.tmp}/flushes")
        self.tool("getprop", "echo OPD2515")
        self.tool("id", "echo 0")
        self.tool("sync", ":")          # would flush every disk of this computer
        if not shutil.which("sha256sum"):
            self.tool("sha256sum", "exec shasum -a 256")
        for name, value in (("BY_NAME", f"{self.tmp}/by-name"), ("SYS_BLOCK", f"{self.tmp}/sys"), ("IS_DEVICE", "-f"),
                            ("DROP_CACHES", f"{self.tmp}/drop_caches"), ("STAGE", f"{self.tmp}/stage/part"),
                            ("WINDOW_FIRST", FIRST), ("TAIL_BLOCKS", TAIL), ("ROOT_MARGIN", 4), ("SEGMENT_PAGES", 256)):
            change = patch.object(ap, name, value)
            change.start()
            self.addCleanup(change.stop)
        self.device = Local(self.tmp / "bin")
        self.backup = self.tmp / "backup"
        self.make_window(self.disk, FIRST, USED)

    def tool(self, name: str, text: str) -> None:
        path = self.tmp / "bin" / name
        path.write_text(f"#!/bin/sh\n{text}\n")
        path.chmod(0o755)

    @staticmethod
    def fat(text: bytes) -> bytes:
        image = bytearray(300 * B)
        image[82:90], image[510:512], image[9000:9000 + len(text)] = b"FAT32   ", b"\x55\xaa", text
        return bytes(image)

    def overlay(self, *args) -> str:
        """PersistOverlay.h compiled for this computer."""
        if not (OVERLAY / "PersistOverlay.h").is_file() or not shutil.which("c++"):
            self.skipTest("needs work/UniXNU and a C++ compiler")
        tool = self.tmp / "overlay"
        if not tool.exists():
            subprocess.run(["c++", "-std=c++17", "-O1", f"-I{OVERLAY}", str(ROOT / "tests/persist_overlay_image.cpp"), "-o", str(tool)],
                           check=True)
        return subprocess.run([str(tool), *map(str, args)], check=True, capture_output=True, text=True).stdout

    @staticmethod
    def make_window(path: Path, first: int, used: list[int], pages: int = PAGES, seed: bytes = bytes(range(1, 33)), tag: int = 0) -> None:
        bits = bytearray(((pages + 32767) // 32768) * B)
        with path.open("r+b") as f:
            for page in used:
                bits[page >> 3] |= 1 << (page & 7)
                f.seek((first + 1 + len(bits) // B + page) * B)
                f.write(bytes((page * 31 + i * 7 + (i >> 8) + tag) & 255 for i in range(B)))
            head = b"SHNGDATA" + struct.pack("<IIQ", 1, 64, pages) + seed + struct.pack("<I", 1 + tag)
            f.seek(first * B)
            f.write((head + struct.pack("<I", zlib.crc32(head))).ljust(B, b"\0") + bits)

    def upgrade(self) -> bytes:
        """What a newer macOS does to the window. Returns the partition as it was before."""
        before = self.disk.read_bytes()
        self.make_window(self.disk, FIRST, sorted({*USED, 3, 9, 500, *range(1500, 2300)}), tag=5)
        self.assertNotEqual(before, self.disk.read_bytes())
        return before

    def run_tool(self, *args, device: Local | None = None) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = ap.main([str(a) for a in args], device or self.device)
        return status, out.getvalue()

    def ok(self, *args, **kwargs) -> str:
        status, text = self.run_tool(*args, **kwargs)
        self.assertEqual(status, 0, text)
        return text

    def stops(self, message: str, *args, **kwargs) -> None:
        status, text = self.run_tool(*args, **kwargs)
        self.assertEqual(status, 1, text)
        self.assertIn(message, text)

    def confirmed(self) -> list[str]:
        return ["--write", "--confirm-partition", "unixnu", "--confirm-bytes", str(self.blocks * B)]

    def patch_disk(self, at: int, data: bytes) -> None:
        with self.disk.open("r+b") as f:
            f.seek(at)
            f.write(data)

    def assert_restored(self, before: bytes) -> None:
        """Header, bitmap and every page in use are back; the rest of the partition was not touched by the restore."""
        now, pages_at = self.disk.read_bytes(), DATA * B
        self.assertEqual(now[:pages_at], before[:pages_at])
        for page in USED:
            at = pages_at + page * B
            self.assertEqual(now[at:at + B], before[at:at + B], f"page {page}")
        self.assertEqual(now[pages_at + PAGES * B:], before[pages_at + PAGES * B:])

    # --- the format

    def test_hand_written_window_equals_the_kernels(self) -> None:
        kernel = self.tmp / "kernel.img"
        kernel.write_bytes(bytes(self.blocks * B))
        self.overlay("make", kernel, FIRST, PAGES, *USED)
        with kernel.open("rb") as f, self.disk.open("rb") as g:
            f.seek(FIRST * B)
            g.seek(FIRST * B)
            self.assertEqual(f.read(2 * B), g.read(2 * B))
        self.assertEqual(self.overlay("open", kernel, FIRST, PAGES), self.overlay("open", self.disk, FIRST, PAGES))

    def test_runs_and_segments(self) -> None:
        bits = bytearray(8)
        for page in (0, 1, 6, 7, 8, 9, 30, 63):
            bits[page >> 3] |= 1 << (page & 7)
        self.assertEqual(list(ap.used_runs(bytes(bits))), [(0, 2), (6, 4), (30, 1), (63, 1)])
        self.assertEqual(list(ap.used_runs(bytes(bits), 4)), [(0, 10), (30, 1), (63, 1)])
        self.assertEqual(list(ap.used_runs(b"\xff" * 3)), [(0, 24)])
        self.assertEqual(list(ap.used_runs(bytes(5))), [])
        self.assertEqual(ap.segments(iter([(0, 10), (30, 1)]), 4), [[(0, 4)], [(4, 4)], [(8, 2), (30, 1)]])

    def test_window_at_its_real_place(self) -> None:
        """20 GiB into a partition of 21.1 GiB, in a sparse file."""
        first, tail = (20 << 30) // B, (1 << 30) // B
        with self.disk.open("wb") as f:
            f.truncate((first + tail + 3 + 40000) * B)
        used = [*USED, 32767, 32768, 39999]
        self.make_window(self.disk, first, used, pages=40000)
        with patch.object(ap, "WINDOW_FIRST", first), patch.object(ap, "TAIL_BLOCKS", tail):
            self.assertIn("已使用", self.ok("data-inspect"))
            self.ok("data-backup", "--out", self.backup)
            self.make_window(self.disk, first, [5], pages=40000, tag=9)
            size = (first + tail + 3 + 40000) * B
            self.ok("data-restore", self.backup, "--write", "--confirm-partition", "unixnu", "--confirm-bytes", size)
            self.ok("data-verify", self.backup, "--device")
        with self.disk.open("rb") as f:
            f.seek((first + 3 + 32768) * B)
            self.assertEqual(f.read(3), bytes((32768 * 31 + i * 7) & 255 for i in range(3)))

    # --- back up and restore

    def test_round_trip_in_every_shell(self) -> None:
        for shell in SHELLS:
            with self.subTest(shell=shell):
                shutil.rmtree(self.backup, ignore_errors=True)
                self.make_window(self.disk, FIRST, USED)
                device = Local(self.tmp / "bin", shell)
                self.ok("data-backup", "--out", self.backup, device=device)
                self.assertEqual(device.writes(), 0)
                self.ok("data-verify", self.backup, "--device", device=device)
                before = self.upgrade()
                self.stops("平板与备份不同", "data-verify", self.backup, "--device", device=device)
                self.assertIn("还原完成", self.ok("data-restore", self.backup, *self.confirmed(), device=device))
                self.assert_restored(before)
                self.ok("data-verify", self.backup, "--device", device=device)
                self.assertEqual(list((self.tmp / "stage").iterdir()), [])
        self.assertEqual((self.tmp / "drop_caches").read_text(), "3\n")

    def test_restored_window_opens_in_the_kernels_code(self) -> None:
        want = self.overlay("open", self.disk, FIRST, PAGES)
        self.assertEqual(want.split()[:2], ["0", str(len(USED))])
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        self.assertNotEqual(self.overlay("open", self.disk, FIRST, PAGES), want)
        self.ok("data-restore", self.backup, *self.confirmed())
        self.assertEqual(self.overlay("open", self.disk, FIRST, PAGES), want)

    def test_without_zstd_and_without_merging(self) -> None:
        with patch.object(ap.shutil, "which", return_value=None):
            self.ok("data-backup", "--out", self.backup, "--merge-gap", 0)
        size = sum(p.stat().st_size for p in self.backup.glob("seg-*.raw"))
        self.assertEqual(size, len(USED) * B)
        before = self.upgrade()
        self.ok("data-restore", self.backup, *self.confirmed())
        self.assert_restored(before)

    def test_restore_compares_only_without_write(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        now, self.device.calls = self.disk.read_bytes(), []
        self.assertIn("没有写入", self.ok("data-restore", self.backup))
        for wrong in (["--write"], ["--write", "--confirm-partition", "unixnu"],
                      ["--write", "--confirm-partition", "unixnu_esp", "--confirm-bytes", self.blocks * B],
                      ["--write", "--confirm-partition", "unixnu", "--confirm-bytes", self.blocks * B - B]):
            self.stops("写入需要", "data-restore", self.backup, *wrong)
        self.assertEqual(self.device.writes(), 0)
        self.assertEqual(self.disk.read_bytes(), now)

    def test_backup_continues_after_every_interruption(self) -> None:
        self.device.fail_at = 10
        rounds = 0
        while self.run_tool("data-backup", "--out", self.backup)[0]:
            manifest = self.backup / "manifest.json"
            if manifest.is_file() and not json.loads(manifest.read_text())["complete"]:
                self.stops("没有完成", "data-verify", self.backup)
            self.device.calls, rounds = [], rounds + 1
            self.device.fail_at = 10 + rounds
            self.assertLess(rounds, 40)
        self.assertGreater(rounds, 2)
        self.device.fail_at = None
        self.ok("data-verify", self.backup, "--device")
        self.assertEqual(list(self.backup.glob("*.part")), [])

    def test_restore_interrupted_anywhere_leaves_no_valid_header_and_continues(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        before = self.upgrade()
        probe = Local(self.tmp / "bin")
        copy = self.disk.read_bytes()
        self.ok("data-restore", self.backup, *self.confirmed(), device=probe)
        total = len(probe.calls)
        for fail_at in range(8, total, 5):
            with self.subTest(fail_at=fail_at):
                self.disk.write_bytes(copy)
                broken = Local(self.tmp / "bin")
                broken.fail_at = fail_at
                self.stops("线断了", "data-restore", self.backup, *self.confirmed(), device=broken)
                header = self.disk.read_bytes()[FIRST * B:(FIRST + 1) * B]
                if broken.writes() == 0 or (broken.writes() == 1 and " of=" in broken.calls[-1]):
                    self.assertEqual(header, copy[FIRST * B:(FIRST + 1) * B])
                elif header != before[FIRST * B:(FIRST + 1) * B]:
                    self.assertEqual(header, bytes(B))
                    self.stops("一次还原没有完成", "data-inspect")
                else:
                    self.assert_restored(before)
                self.ok("data-restore", self.backup, *self.confirmed())
                self.assert_restored(before)

    # --- damage

    def test_damaged_header_or_bitmap_on_the_tablet(self) -> None:
        good = self.disk.read_bytes()
        cases = (("已损坏（版本", FIRST * B + 20, b"\x01"), ("不是 SHNGDATA", FIRST * B, b"X"),
                 ("最后一页之后", DATA * B - 1, b"\x80"), ("最后一页之后", (FIRST + 1) * B + PAGES // 8, b"\x01"),
                 ("头是空的", FIRST * B, bytes(B)))
        for message, at, data in cases:
            with self.subTest(message=message, at=at):
                self.disk.write_bytes(good)
                self.patch_disk(at, data)
                self.stops(message, "data-backup", "--out", self.backup)
                self.assertFalse(self.backup.exists())

    def test_window_that_does_not_fit_the_partition(self) -> None:
        with self.disk.open("r+b") as f:
            f.truncate((self.blocks - 6) * B)
        self.stops("超出分区可用", "data-backup", "--out", self.backup)

    def test_partition_of_another_size(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        with self.disk.open("r+b") as f:
            f.truncate((self.blocks + 1) * B)
        now = self.disk.read_bytes()
        self.stops("不能还原", "data-restore", self.backup, "--write", "--confirm-partition", "unixnu",
                   "--confirm-bytes", (self.blocks + 1) * B)
        self.assertEqual(self.disk.read_bytes(), now)

    def test_window_of_another_seed_or_with_a_damaged_header(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        before = self.disk.read_bytes()
        cases = (("另一个种子", lambda: self.make_window(self.disk, FIRST, [5, 9], seed=bytes(32), tag=3)),
                 ("另一个种子或大小", lambda: self.make_window(self.disk, FIRST, [5, 9], pages=PAGES - 8, tag=3)),
                 ("头已损坏", lambda: self.patch_disk(FIRST * B + 20, b"\x01")),
                 ("不是 SHNGDATA", lambda: self.patch_disk(FIRST * B, os.urandom(2 * B))))
        for message, change in cases:
            with self.subTest(message=message):
                self.disk.write_bytes(before)
                change()
                now, self.device.calls = self.disk.read_bytes(), []
                for args in ([], self.confirmed()):
                    self.stops(message, "data-restore", self.backup, *args)
                    status, text = self.run_tool("data-restore", self.backup, *args)
                    self.assertIn("--replace-other-data", text)
                    self.assertIn("scratch-data.img", text)
                text = self.ok("data-restore", self.backup, "--replace-other-data")
                self.assertIn(f"--confirm-bytes {self.blocks * B} --replace-other-data", text)
                self.stops("写入需要", "data-restore", self.backup, "--replace-other-data", "--write")
                self.stops("写入需要", "data-restore", self.backup, "--replace-other-data", "--write", "--confirm-partition", "unixnu",
                           "--confirm-bytes", self.blocks * B - B)
                self.assertEqual(self.device.writes(), 0)
                self.assertEqual(self.disk.read_bytes(), now)
                self.ok("data-restore", self.backup, "--replace-other-data", *self.confirmed())
                self.assert_restored(before)
                self.ok("data-verify", self.backup, "--device")

    def test_replacing_other_data_still_needs_the_same_partition_size(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        with self.disk.open("r+b") as f:
            f.truncate((self.blocks + 1) * B)
        self.patch_disk(FIRST * B, b"X")
        self.stops("不能还原", "data-restore", self.backup, "--replace-other-data", "--write", "--confirm-partition", "unixnu",
                   "--confirm-bytes", (self.blocks + 1) * B)
        self.assertEqual(self.device.writes(), 0)

    def test_damaged_backup_is_not_restored(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        segment = sorted(self.backup.glob("seg-*"))[1]
        for path in (segment, self.backup / "bitmap.bin", self.backup / "header.bin"):
            good = path.read_bytes()
            for bad in (good[:-1], good[:len(good) // 2] + bytes([good[len(good) // 2] ^ 1]) + good[len(good) // 2 + 1:]):
                with self.subTest(path=path.name, size=len(bad)):
                    path.write_bytes(bad)
                    self.stops("损坏", "data-restore", self.backup, *self.confirmed())
            path.write_bytes(good)
        segment.unlink()
        self.stops("缺失", "data-restore", self.backup, *self.confirmed())
        self.assertEqual(self.device.writes(), 0)

    def files(self) -> dict[str, tuple[bytes, int]]:
        return {p.name: (p.read_bytes(), p.stat().st_mtime_ns) for p in self.backup.iterdir()}

    def unfinished(self) -> None:
        """A backup whose segments are all there, broken off before the comparison with the tablet."""
        self.ok("data-backup", "--out", self.backup)
        manifest = self.backup / "manifest.json"
        manifest.write_text(json.dumps({**json.loads(manifest.read_text()), "complete": False}))

    def test_damaged_segment_is_read_again_until_the_backup_is_finished(self) -> None:
        self.unfinished()
        segment = sorted(self.backup.glob("seg-*"))[0]
        segment.write_bytes(segment.read_bytes()[:100])
        self.ok("data-backup", "--out", self.backup)
        self.ok("data-verify", self.backup, "--device")
        segment.write_bytes(segment.read_bytes()[:100])
        files = self.files()
        self.stops("换一个新目录", "data-backup", "--out", self.backup)
        self.assertEqual(self.files(), files)

    def test_backup_without_its_manifest_is_not_overwritten(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        (self.backup / "manifest.json").unlink()
        files = self.files()
        self.stops("没有 manifest.json", "data-backup", "--out", self.backup)
        self.assertEqual(self.files(), files)

    def test_macos_ran_between_two_parts_of_a_backup(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        self.stops("期间启动过 macOS", "data-backup", "--out", self.backup)

    def test_finished_backup_never_changes(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        files, before = self.files(), self.disk.read_bytes()
        self.assertIn("与平板一致", self.ok("data-backup", "--out", self.backup))
        self.assertEqual(self.files(), files)
        self.patch_disk((DATA + 1200) * B, b"changed")      # a page in use: header and bitmap stay the same
        for _ in range(2):
            self.stops("换一个新目录", "data-backup", "--out", self.backup)
            self.assertEqual(self.files(), files)
        self.ok("data-restore", self.backup, *self.confirmed())
        self.assert_restored(before)

    def test_page_changed_since_an_earlier_part_of_the_backup(self) -> None:
        self.unfinished()
        files = self.files()
        self.patch_disk((DATA + 1200) * B, b"changed")
        for _ in range(2):
            self.stops("换一个新目录", "data-backup", "--out", self.backup)
            self.assertEqual(self.files(), files)

    def test_page_changed_while_it_was_copied(self) -> None:
        real = ap.Partition.read

        def read(part, extents, sink):
            digest = real(part, extents, sink)
            if any(first <= DATA + 1200 < first + count for first, count in extents):
                self.patch_disk((DATA + 1200) * B, b"changed")
            return digest

        with patch.object(ap.Partition, "read", read):
            self.stops("与平板不一致", "data-backup", "--out", self.backup)
        self.stops("没有完成", "data-restore", self.backup)
        self.ok("data-backup", "--out", self.backup)
        self.ok("data-verify", self.backup, "--device")

    def test_read_error_is_an_error(self) -> None:
        dd = shutil.which("dd")
        self.tool("dd", f'case "$*" in *"skip={DATA + 1000} "*) echo "dd: I/O error" >&2; exit 1;; esac; exec {dd} "$@"')
        self.stops("I/O error", "data-backup", "--out", self.backup)
        part = ap.Partition(self.device, "unixnu")
        with self.assertRaisesRegex(ap.Stop, "SHA-256失败|SHA-256 失败"):
            part.sha256([(DATA + 1000, 2)])

    def test_write_that_did_not_reach_the_flash(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        self.device.after_write = lambda: self.patch_disk(DATA * B + 5, b"\xee\xee")
        self.stops("回读的 SHA-256 不符", "data-restore", self.backup, *self.confirmed())

    def test_write_error_is_an_error(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        self.upgrade()
        dd = shutil.which("dd")
        self.tool("dd", f'case "$*" in *of=*) exit 1;; esac; exec {dd} "$@"')
        self.stops("退出状态 23", "data-restore", self.backup, *self.confirmed())

    # --- the tablet

    def test_wrong_tablet_partition_or_channel(self) -> None:
        self.tool("getprop", "echo OPD2516")
        self.stops("机型不是", "data-inspect")
        self.tool("getprop", "echo OPD2515")
        (self.tmp / "sys/sda16/uevent").write_text("PARTNAME=userdata\n")
        self.stops("分区名不是 unixnu", "data-inspect")
        self.tool("id", "echo 2000")
        self.stops("没有 root", "data-inspect")
        self.tool("id", "echo 0")
        self.tool("cat", "LC_ALL=C tr -d '\\r'")
        self.stops("改动了二进制数据", "data-inspect")
        with self.assertRaisesRegex(ap.Stop, "只能操作"):
            ap.Partition(self.device, "userdata")

    def test_exit_status_that_gets_lost(self) -> None:
        class Lossy(Local):
            def argv(self, script: str) -> list[str]:
                return super().argv(f"({script}); true")
        self.stops("没有传回退出状态", "data-inspect", device=Lossy(self.tmp / "bin"))

    def test_adb_command_line(self) -> None:
        argv = ap.Device("SERIAL").argv("echo 'a b' \"$x\"")
        self.assertEqual(argv[:5], ["adb", "-s", "SERIAL", "shell", "-T"])
        shown = subprocess.run(["sh", "-c", "su() { printf '%s|' \"$@\"; }; " + argv[5]], capture_output=True, text=True).stdout
        self.assertEqual(shown, "-c|echo 'a b' \"$x\"|")

    # --- whole images

    def system_image(self, blocks: int, build: str, known: bool = True) -> Path:
        """Header, one window, its hash table. `known`: the image belongs to a build the scripts list."""
        window = os.urandom((blocks - 2) * B)
        table = b"".join(hashlib.sha256(window[at:at + B]).digest() for at in range(0, len(window), B))
        head = b"SHNGROOT" + struct.pack("<IIQ", 2, 2, blocks * B)
        for name, at, data, block, flags in ((b"OS", B, window, 512, 1), (b"OS.vroot", (blocks - 1) * B, table, B, 3)):
            head += struct.pack("<32sQQII32s40s", name, at, len(data), block, flags, hashlib.sha256(data).digest(), b"")
        head = head.ljust(4064, b"\0")
        path = self.tmp / f"root-{build}.img"
        path.write_bytes(head + hashlib.sha256(head).digest() + window + table.ljust(B, b"\0"))
        if known:
            change = patch.dict(ap.build_shngroot.WINDOWS, {build: [{
                "name": "OS", "image_bytes": len(window), "image_sha256": hashlib.sha256(window).hexdigest(),
                "blocks": blocks - 2, "table_sha256": hashlib.sha256(table).hexdigest()}]})
            change.start()
            self.addCleanup(change.stop)
        return path

    def test_system_disk(self) -> None:
        window = self.disk.read_bytes()[FIRST * B:]
        image = self.system_image(FIRST - 4, "1A1")
        self.system_image(FIRST - 4, "1A2")
        with patch.object(ap, "SEGMENT_PAGES", 16):
            self.stops("没有写入", "image-write", image, "--partition", "unixnu")
            self.stops("写入需要", "image-write", image, "--partition", "unixnu", "--write")
            self.assertEqual(self.device.writes(), 0)
            self.device.fail_at = len(self.device.calls) + 20
            self.stops("线断了", "image-write", image, "--partition", "unixnu", *self.confirmed())
            self.device.fail_at, self.device.calls = None, []
            self.assertIn("一致", self.ok("image-write", image, "--partition", "unixnu", *self.confirmed()))
            self.assertLess(self.device.writes(), 4)
            text = self.ok("image-write", image, "--partition", "unixnu")
            self.assertIn("一致", text)
            self.assertIn(f"macOS 1A1，manifest SHA-256 {hashlib.sha256(image.read_bytes()[:B]).hexdigest()}", text)
        now = self.disk.read_bytes()
        self.assertEqual(now[:image.stat().st_size], image.read_bytes())
        self.assertEqual(now[FIRST * B:], window)

    def test_images_that_do_not_belong(self) -> None:
        self.stops("数据区", "image-write", self.system_image(FIRST - 3, "1A2"), "--partition", "unixnu", *self.confirmed())
        damaged = self.system_image(10, "1A3")
        header_and_data = bytearray(damaged.read_bytes())
        header_and_data[100] ^= 1
        damaged.write_bytes(header_and_data)
        self.stops("不是系统盘映像", "image-write", damaged, "--partition", "unixnu", *self.confirmed())
        self.stops("整分区备份", "image-write", self.system_image(10, "1A4"), "--partition", "unixnu_esp")
        self.stops("内核不会接受", "image-write", self.system_image(10, "1A5", known=False), "--partition", "unixnu", *self.confirmed())
        self.assertEqual(self.device.writes(), 0)

    def test_damaged_system_disk_image_with_a_good_header(self) -> None:
        image = self.system_image(20, "1A1")
        good, now = image.read_bytes(), self.disk.read_bytes()
        flipped = lambda at: good[:at] + bytes([good[at] ^ 1]) + good[at + 1:]
        for name, bad in (("copy broke off", good[:4 * B]), ("copy continued", good + bytes(B)),
                          ("window", flipped(9 * B + 7)), ("hash table", flipped(19 * B + 3))):
            for args in ([], self.confirmed()):
                with self.subTest(name=name, write=bool(args)):
                    image.write_bytes(bad)
                    self.stops("不完整或已损坏", "image-write", image, "--partition", "unixnu", *args)
        self.assertEqual(self.device.writes(), 0)
        self.assertEqual(self.disk.read_bytes(), now)

    def test_boot_partition(self) -> None:
        saved = self.tmp / "esp.img"
        self.ok("image-read", "--partition", "unixnu_esp", "--out", saved)
        self.assertEqual(saved.read_bytes(), self.esp.read_bytes())
        self.stops("已存在", "image-read", "--partition", "unixnu_esp", "--out", saved)
        self.esp.write_bytes(self.fat(b"other"))
        size = self.esp.stat().st_size
        self.ok("image-write", saved, "--partition", "unixnu_esp", "--write", "--confirm-partition", "unixnu_esp", "--confirm-bytes", size)
        self.assertEqual(saved.read_bytes(), self.esp.read_bytes())

    def test_manifest_lists_every_file(self) -> None:
        self.ok("data-backup", "--out", self.backup)
        info = json.loads((self.backup / "manifest.json").read_text())
        self.assertTrue(info["complete"])
        self.assertEqual(len(info["segments"]), len(list(self.backup.glob("seg-*"))))
        self.assertEqual(info["partition_bytes"], self.blocks * B)


if __name__ == "__main__":
    unittest.main()
