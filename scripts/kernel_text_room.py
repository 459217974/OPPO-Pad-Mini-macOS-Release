#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Report how much room the kernel's __TEXT (constants and strings) has left in the kernel collection.

XnuPrelink places native __TEXT in one free run of the collection's __PRELINK_TEXT. The run is bounded by the next
retained kext, so its size does not grow with the kernel.

  kernel_text_room.py                  after a build: warn when less than 32 KiB is left
  kernel_text_room.py --failed-since T after a failed build: when __TEXT did not fit, list the objects that use most of it
"""
from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import os
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
OS_PROFILE = {"26C5035r": "macos-27.3-26C5035r", "26C91": "macos-27.3.1-26C91"}[os.environ.get("OPD_OS_BUILD") or "26C5035r"]
OUT_BASE = ROOT / f"work/UniXNU/out/opd2515/{OS_PROFILE}/opd2515_macos"
LINKED = "tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped"
WARN_BELOW = 32 * 1024
PAGE = 0x1000  # XnuPrelink maps __TEXT in whole 4 KiB pages when 16 KiB pages do not fit
TOP = 12

OVERFLOW = re.compile(r"No room for (0x[0-9a-f]+) bytes in __PRELINK_TEXT: (?:the largest free run is )?(0x[0-9a-f]+) bytes")


class MachO:
    """Segments, sections, fileset entries and linked object names of one 64-bit Mach-O header."""

    def __init__(self, data: bytes, at: int = 0):
        if data[at:at + 4] != b"\xcf\xfa\xed\xfe":
            raise ValueError(f"no 64-bit Mach-O header at {at:#x}")
        self.data = data
        self.segments: dict[str, tuple[int, int]] = {}
        self.sections: list[tuple[str, str, int, int, int, int]] = []  # segment, name, address, size, offset, flags
        self.entries: dict[str, int] = {}
        self.symtab = (0, 0, 0)
        count, = struct.unpack_from("<I", data, at + 16)
        pos = at + 32
        for _ in range(count):
            command, length = struct.unpack_from("<2I", data, pos)
            if command == 0x19:  # LC_SEGMENT_64
                name, address, size = struct.unpack_from("<16sQQ", data, pos + 8)
                self.segments[_name(name)] = (address, size)
                for index in range(struct.unpack_from("<I", data, pos + 64)[0]):
                    sect, seg, start, span, offset = struct.unpack_from("<16s16sQQI", data, pos + 72 + 80 * index)
                    flags, = struct.unpack_from("<I", data, pos + 72 + 80 * index + 64)
                    self.sections.append((_name(seg), _name(sect), start, span, offset, flags))
            elif command == 0x2:  # LC_SYMTAB
                self.symtab = struct.unpack_from("<3I", data, pos + 8)
            elif command == 0x80000035:  # LC_FILESET_ENTRY
                offset, name_at = struct.unpack_from("<QI", data, pos + 16)
                self.entries[_string(data, pos + name_at)] = offset
            pos += length

    def linked_objects(self) -> list[str]:
        """Names from the debug map: "path/file.o" or "path/lib.a(file.o)"."""
        symbols, count, strings = self.symtab
        found = []
        for index in range(count):
            strx, kind = struct.unpack_from("<IB", self.data, symbols + 16 * index)
            if kind == 0x66:  # N_OSO
                found.append(_string(self.data, strings + strx))
        return found


def _name(raw: bytes) -> str:
    return raw.partition(b"\0")[0].decode()


def _string(data: bytes, at: int) -> str:
    return data[at:data.index(b"\0", at)].decode()


def _used(sections: list[tuple], start: int) -> int:
    return max(address + size - start for segment, _, address, size, _, _ in sections if segment == "__TEXT" and size)


def room_left(data: bytes) -> tuple[int, int]:
    """(bytes used by native __TEXT, bytes left in its free run) of a finished collection."""
    root = MachO(data)
    kernel = MachO(data, root.entries["com.apple.kernel"])
    start, _ = kernel.segments["__TEXT"]
    base, size = root.segments["__PRELINK_TEXT"]
    limit = base + size
    if not base <= start < limit:
        raise ValueError("native __TEXT is outside __PRELINK_TEXT")
    for ident, offset in root.entries.items():
        if ident != "com.apple.kernel":
            for address, span in MachO(data, offset).segments.values():
                if span and start <= address < limit:
                    limit = address
    used = _used(kernel.sections, start)
    return used, (limit - start) // PAGE * PAGE - used


def _archive(path: str) -> dict[str, bytes]:
    data = Path(path).read_bytes()
    members, pos = {}, 8
    while pos + 60 <= len(data):
        name, size = data[pos:pos + 16].decode().strip(), int(data[pos + 48:pos + 58])
        body = data[pos + 60:pos + 60 + size]
        if name.startswith("#1/"):
            length = int(name[3:])
            name, body = _name(body[:length]), body[length:]
        members.setdefault(name, body)
        pos += 60 + size + (size & 1)
    return members


def text_by_object(names: list[str]) -> list[tuple[int, str]]:
    """Bytes of __TEXT each object alone accounts for. The linker keeps one copy of equal strings, so a string that several
    objects use is counted for none of them."""
    archives: dict[str, dict[str, bytes]] = {}
    sizes, strings = {}, {}
    for name in dict.fromkeys(names):
        library, _, member = name.partition("(")
        try:
            if member:
                if library not in archives:
                    archives[library] = _archive(library)
                data = archives[library][member.rstrip(")")]
            else:
                data = Path(name).read_bytes()
            image = MachO(data)
        except (OSError, KeyError, ValueError):
            continue
        label = f"{Path(library).name}({member}" if member else Path(name).name
        own, size = set(), 0
        for segment, section, _, span, offset, flags in image.sections:
            if segment != "__TEXT" or section == "__text" or flags & 0x80000000:
                continue  # the kernel link moves code to __TEXT_EXEC
            if flags & 0xFF == 2:  # S_CSTRING_LITERALS
                own.update(data[offset:offset + span].split(b"\0"))
            else:
                size += span
        sizes[label], strings[label] = sizes.get(label, 0) + size, strings.get(label, set()) | own
    users = Counter(text for own in strings.values() for text in own)
    return sorted(((size + sum(len(text) + 1 for text in strings[label] if users[text] == 1), label)
                   for label, size in sizes.items()), reverse=True)


def report_success(collection: Path) -> None:
    used, left = room_left(collection.read_bytes())
    if left < WARN_BELOW:
        print(f"WARNING: kernel __TEXT has {left} bytes left ({used} used); a build that needs more fails in XnuPrelink")


def report_failure(log: Path, linked: Path, since: float) -> bool:
    if not log.is_file() or log.stat().st_mtime < since:
        return False
    match = OVERFLOW.search(log.read_text(errors="replace"))
    if match is None:
        return False
    free = int(match[2], 16) // PAGE * PAGE
    kernel = MachO(linked.read_bytes())
    used = _used(kernel.sections, kernel.segments["__TEXT"][0])
    print(f"ERROR: kernel __TEXT needs {used} bytes and the collection has {free} ({used - free} too many)")
    print("Objects with the most constants and strings in __TEXT:")
    for size, label in text_by_object(kernel.linked_objects())[:TOP]:
        print(f"  {size:8d}  {label}")
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out-base", type=Path, default=OUT_BASE)
    parser.add_argument("--failed-since", type=float, metavar="EPOCH",
                        help="explain a failed build that started at this time")
    args = parser.parse_args()
    try:
        if args.failed_since is None:
            report_success(args.out_base / "kernel/kernel.macho")
        else:
            report_failure(args.out_base / "logs/prelink.log", args.out_base / LINKED, args.failed_since)
    except (OSError, KeyError, ValueError, struct.error) as error:
        print(f"cannot measure kernel __TEXT: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
