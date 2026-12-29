# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Check the kernel __TEXT room report with synthetic Mach-O files, and how the build runs it."""
from __future__ import annotations

from contextlib import redirect_stdout
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import kernel_text_room as room


def macho(filetype, commands, tail=b""):
    loads = b"".join(commands)
    return struct.pack("<8I", 0xFEEDFACF, 0x100000C, 2, filetype, len(commands), len(loads), 0, 0) + loads + tail


def segment(name, address, size, sections=()):
    body = b"".join(struct.pack("<16s16sQQ8I", sect, name, start, span, offset, 0, 0, 0, flags, 0, 0, 0)
                    for sect, start, span, offset, flags in sections)
    return struct.pack("<II16s4Q4I", 0x19, 72 + len(body), name, address, size, 0, 0, 1, 1, len(sections), 0) + body


def entry(name, offset):
    label = (name + b"\0").ljust((len(name) + 8) & ~7, b"\0")
    return struct.pack("<IIQQII", 0x80000035, 32 + len(label), 0, offset, 32, 0) + label


def fileset(used, next_kext=0x115750):
    """Native __TEXT at 0x104000 and the next kext at next_kext, listed after one that lies below."""
    root = macho(12, [segment(b"__PRELINK_TEXT", 0x100000, 0x40000), entry(b"com.apple.kernel", 0x400),
                      entry(b"below", 0x800), entry(b"next", 0xC00)])
    native = macho(2, [segment(b"__TEXT", 0x104000, 0x20000, [(b"__const", 0x104100, used - 0x100, 0, 0)])])
    return (root.ljust(0x400, b"\0") + native.ljust(0x400, b"\0")
            + macho(11, [segment(b"__TEXT", 0x100000, 0x3000)]).ljust(0x400, b"\0")
            + macho(11, [segment(b"__EMPTY", 0x105000, 0), segment(b"__TEXT", next_kext, 0x1000)]))


def object_file(const, strings, code=0):
    header = 32 + 72 + 80 * 3
    return macho(1, [segment(b"__TEXT", 0, 0, [
        (b"__const", 0, const, header, 0), (b"__cstring", 0, len(strings), header + const, 2),
        (b"__text", 0, code, 0, 0x80000400)])], bytes(const) + strings)


def linked_kernel(used, objects):
    names = b"\0" + b"".join(name.encode() + b"\0" for name in objects)
    symbols, at = b"", 1
    for name in objects:
        symbols += struct.pack("<IBBHQ", at, 0x66, 0, 1, 0)
        at += len(name.encode()) + 1
    text = segment(b"__TEXT", 0x1000, 0x20000, [(b"__const", 0x1000, used, 0, 0)])
    start = 32 + len(text) + 24
    return macho(2, [text, struct.pack("<6I", 2, 24, start, len(objects), start + len(symbols), len(names))],
                 symbols + names)


class KernelTextRoomTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)

    def test_room_ends_at_the_last_whole_page_below_the_next_kext(self):
        self.assertEqual(room.room_left(fileset(0x8000)), (0x8000, 0x11000 - 0x8000))
        self.assertEqual(room.room_left(fileset(0x8000, 0x120000)), (0x8000, 0x1C000 - 0x8000))

    def test_warning_only_below_the_limit(self):
        collection = self.path / "kernel.macho"
        for left, warns in ((room.WARN_BELOW, False), (room.WARN_BELOW - 1, True)):
            collection.write_bytes(fileset(0x11000 - left))
            output = io.StringIO()
            with redirect_stdout(output):
                room.report_success(collection)
            self.assertEqual(f"{left} bytes left" in output.getvalue(), warns)
            self.assertEqual(bool(output.getvalue()), warns)

    def failed_build(self, message):
        big, archive = self.path / "big.o", self.path / "lib.a"
        big.write_bytes(object_file(300, b"shared\0only big\0", code=9000))
        member = object_file(10, b"shared\0")
        archive.write_bytes(b"!<arch>\n" + b"#1/8".ljust(16) + b" " * 32 + str(len(member) + 8).encode().ljust(10)
                            + b"`\n" + b"small.o\0" + member)
        linked, log = self.path / "kernel", self.path / "prelink.log"
        linked.write_bytes(linked_kernel(0x12345, [str(big), f"{archive}(small.o)", str(self.path / "gone.o")]))
        log.write_text(message)
        return log, linked

    def test_overflow_lists_the_largest_objects(self):
        for message in ("ValueError: No room for 0x13000 bytes in __PRELINK_TEXT: the largest free run is 0x11750 bytes",
                        "ValueError: No room for 0x12345 bytes in __PRELINK_TEXT: 0x11000 bytes of whole pages are free"):
            log, linked = self.failed_build(message)
            output = io.StringIO()
            with redirect_stdout(output):
                self.assertTrue(room.report_failure(log, linked, log.stat().st_mtime))
            lines = output.getvalue().splitlines()
            self.assertIn(f"{0x12345 - 0x11000} too many", lines[0])
            # Code and the string that both objects use belong to neither.
            self.assertEqual([line.split() for line in lines[2:]], [["309", "big.o"], ["10", "lib.a(small.o)"]])

    def test_command_line_reads_the_build_output_tree(self):
        log, linked = self.failed_build(
            "ValueError: No room for 0x13000 bytes in __PRELINK_TEXT: the largest free run is 0x11750 bytes")
        out = self.path / "out"
        for source, target in ((log, "logs/prelink.log"),
                               (linked, "tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped")):
            (out / target).parent.mkdir(parents=True)
            source.rename(out / target)
        (out / "kernel").mkdir()
        (out / "kernel/kernel.macho").write_bytes(fileset(0x11000 - 100))
        for arguments, expected in ((["--failed-since", "0"], "309  big.o"), ([], "100 bytes left")):
            output = io.StringIO()
            with mock.patch.object(sys, "argv", ["kernel_text_room.py", "--out-base", str(out), *arguments]), \
                    redirect_stdout(output):
                self.assertEqual(room.main(), 0)
            self.assertIn(expected, output.getvalue())

    def test_other_failures_and_old_logs_print_nothing(self):
        log, linked = self.failed_build("ValueError: No room for 0x13000 bytes in __DATA: the largest free run is 0x10 bytes")
        output = io.StringIO()
        with redirect_stdout(output):
            self.assertFalse(room.report_failure(log, linked, 0))
            log.write_text("No room for 0x13000 bytes in __PRELINK_TEXT: the largest free run is 0x11750 bytes")
            self.assertFalse(room.report_failure(log, linked, log.stat().st_mtime + 1))
            self.assertFalse(room.report_failure(self.path / "absent", linked, 0))
        self.assertEqual(output.getvalue(), "")

    def test_payload_locale_is_scoped_to_the_mtools_step(self):
        script = (ROOT / "scripts/build_and_audit.sh").read_text()
        start = script.index('  KERNEL_START="$(date +%s)"')
        end = './unixnu payload --os "$OS_PROFILE")'
        step = script[start:script.index(end, start) + len(end)]
        (self.path / "work/UniXNU").mkdir(parents=True)
        (self.path / "scripts").mkdir()
        (self.path / "scripts/kernel_text_room.py").write_text("")
        tool = self.path / "work/UniXNU/unixnu"
        tool.write_text('#!/bin/sh\n'
                        'test "$2" = --os && test "$3" = x && test -z "$SDKROOT" || exit 19\n'
                        'printf "%s %s\\n" "$1" "$LC_ALL"\n'
                        'if test "$1" = payload; then exit "$RESULT"; fi\n')
        tool.chmod(0o755)
        command = ('set -euo pipefail\nROOT="$1" OS_PROFILE=x OSTYPE="$2"\n'
                   'export LC_ALL=C SDKROOT=unused RESULT="$3"\n' + textwrap.dedent(step) +
                   '\nprintf "parent %s %s\\n" "$LC_ALL" "$SDKROOT"\n')
        for system, locale in [("darwin24", "en_US.UTF-8"), ("linux-gnu", "C")]:
            for status in (0, 13):
                with self.subTest(system=system, status=status):
                    result = subprocess.run(["bash", "-c", command, "-", self.path, system, str(status)],
                                            stdin=subprocess.DEVNULL, capture_output=True, text=True)
                    expected = ["kernel C", "payload " + locale]
                    if not status:
                        expected.append("parent C unused")
                    self.assertEqual((result.returncode, result.stdout.splitlines()), (status, expected), result.stderr)

    def test_build_reports_and_keeps_the_kernel_exit_status(self):
        script = (ROOT / "scripts/build_and_audit.sh").read_text()
        start = script.index('  KERNEL_START="$(date +%s)"')
        end = './unixnu payload --os "$OS_PROFILE")'
        step = script[start:script.index(end, start) + len(end)]
        (self.path / "work/UniXNU").mkdir(parents=True)
        (self.path / "scripts").mkdir()
        (self.path / "scripts/kernel_text_room.py").write_text("import sys; print('room', *sys.argv[1:2]); sys.exit(1)")
        tool = self.path / "work/UniXNU/unixnu"
        for status, expected in ((0, ["kernel", "room", "payload"]), (7, ["kernel", "room --failed-since"])):
            tool.write_text(f'#!/bin/sh\necho "$1"\n[ "$1" = kernel ] && exit {status}\nexit 0\n')
            tool.chmod(0o755)
            result = subprocess.run(["bash", "-c", f'set -euo pipefail\nROOT="$1" OS_PROFILE=x\n{textwrap.dedent(step)}', "-", self.path],
                                    stdin=subprocess.DEVNULL, capture_output=True, text=True)
            self.assertEqual((result.returncode, result.stdout.splitlines()), (status, expected), result.stderr)


if __name__ == "__main__":
    unittest.main()
