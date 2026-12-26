#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Relocate the board's signed-text fixups from one macOS build to another, offline.

`[payload] text_fixups` in board.toml names a file, a byte offset and the instructions to replace, so every entry
belongs to one build. This tool reads the files of that build and the files of a target build (both read-only) and
finds each entry again by the instructions around it.

  python3 scripts/relocate_text_fixups.py \\
      --source-root <mounted OS dmg of the current build> --source-root <mounted SystemOS dmg> \\
      --target-root / --report out/relocate/report.json --draft-dir out/relocate

Every entry ends in one of these states:
  unique     one place matches; `review` lists what a person still has to check, and is empty for a full match
  ambiguous  several places match equally well
  missing    nothing matches well enough; the closest places are listed as hints, and with them the places between
             the neighbouring entries that hold the same original instructions
A fourth state, placed, marks an entry whose place a person gave after reading both disassemblies: with
--place NAME+OLD=NEW, or in board/opd2515/configs/text-fixup-places.toml under the source and target build. The same
form confirms a branch destination, or what a replaced instruction reaches.

Besides differing instructions, `review` names code that the source build holds more than once (the match may be the
other copy), an address or branch destination read from such an uncertain place, and a replaced call or address load
that reaches something else, or cannot be shown to reach the same thing.

A match proves that the code is the same, not that the fixup still has the wanted effect on the device.

PC-relative instructions (adr, adrp, bl, b, b.cond, cbz, tbz) hold a distance, so an entry that contains one is
encoded again for its new address. The destination is found through another instruction of the source build that
reaches the same address.

The report holds offsets, scores and SHA-256 digests only. The drafts hold the same short original/replacement
strings that board.toml needs; they are written only to --draft-dir and are not meant to be committed.

Exit code: 0 when every entry is unique or placed without review items, 1 when a person has to look, 2 on unusable input.
"""
from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import plistlib
import re
import struct
import sys
import tomllib
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD_TOML = ROOT / "board/opd2515/board.toml"
PLACES_TOML = ROOT / "board/opd2515/configs/text-fixup-places.toml"

WINDOW = 48           # instructions compared on each side of an entry
LEAD = 256            # instructions before the window, read only to learn which registers hold a page address
MIN_SCORE = 0.80      # below this share of equal instructions a place is only a hint
RUN = 3               # consecutive position-independent instructions used as a search key
MAX_KEY_HITS = 4000   # a key that occurs more often than this says nothing about the place
NEAR = 0x1000         # slack around the position the neighbouring entries predict
XREF_REACH = 0x400000  # bytes searched on each side for another reference to the same address
PAIR_REACH = 8        # instructions after an adrp in which its low 12 bits are looked for
FIXUP_MAX_BYTES = 16  # CS_TEXT_FIXUP_BYTES of the kernel's parser
KERNEL_PAGE = 0x4000

# Where files named by bare name in board.toml live. The kernel matches the vnode name alone.
SEARCH = (
    "System/Library/dyld/{n}",
    "System/Cryptexes/OS/System/Library/dyld/{n}",
    "usr/libexec/{n}",
    "System/Library/CoreServices/{n}.app/Contents/MacOS/{n}",
    "System/Library/CoreServices/{n}",
    "System/Library/PrivateFrameworks/*.framework/Support/{n}",
    "System/Library/PrivateFrameworks/*.framework/Versions/A/Support/{n}",
    "System/Library/Frameworks/*.framework/Versions/A/Support/{n}",
)


class InputError(RuntimeError):
    pass


# ---- board.toml entries ----

@dataclass(frozen=True)
class Fixup:
    name: str
    offset: int
    original: bytes
    replacement: bytes

    @classmethod
    def parse(cls, text: str) -> "Fixup":
        try:
            name, off, old, new = text.split(",")
            f = cls(name, int(off, 16), bytes.fromhex(old), bytes.fromhex(new))
        except ValueError as e:
            raise InputError(f"malformed text fixup {text!r}: {e}") from e
        if not name or not f.original or len(f.original) != len(f.replacement):
            raise InputError(f"malformed text fixup {text!r}")
        if len(f.original) > FIXUP_MAX_BYTES or len(f.original) % 4 or f.offset % 4:
            raise InputError(f"text fixup {text!r} is not 1 to 4 aligned instructions")
        return f

    def confirmable(self) -> set[int]:
        """The file offsets a person may give a place for: the entry's instructions and where its branches go."""
        out = set()
        for data in (self.original, self.replacement):
            for i, (w,) in enumerate(struct.iter_unpack("<I", data)):
                at = self.offset + 4 * i
                out.add(at)
                if pcrel_kind(w) in ("b", "b14", "b19"):
                    out.add(pcrel_dest(w, at))       # source and destination share a region, so offsets work as addresses
        return out

    def format(self) -> str:
        return f"{self.name},{self.offset:x},{self.original.hex()},{self.replacement.hex()}"


# ---- arm64 encodings ----

def _sx(value: int, bits: int) -> int:
    return value - (1 << bits) if value >> (bits - 1) else value


def pcrel_kind(w: int) -> str | None:
    if w & 0x9F000000 == 0x90000000:
        return "adrp"
    if w & 0x9F000000 == 0x10000000:
        return "adr"
    if w & 0xFC000000 == 0x94000000:
        return "bl"
    if w & 0xFC000000 == 0x14000000:
        return "b"
    if w & 0xFF000000 == 0x54000000 or w & 0x7E000000 == 0x34000000:
        return "b19"          # b.cond, cbz, cbnz
    if w & 0x7E000000 == 0x36000000:
        return "b14"          # tbz, tbnz
    if w & 0x3B000000 == 0x18000000:
        return "literal"
    return None


def pcrel_dest(w: int, pc: int) -> int:
    kind = pcrel_kind(w)
    if kind in ("adr", "adrp"):
        imm = _sx((w >> 5 & 0x7FFFF) << 2 | (w >> 29 & 3), 21)
        return (pc & ~0xFFF) + (imm << 12) if kind == "adrp" else pc + imm
    if kind in ("b", "bl"):
        return pc + (_sx(w & 0x3FFFFFF, 26) << 2)
    if kind in ("b19", "literal"):
        return pc + (_sx(w >> 5 & 0x7FFFF, 19) << 2)
    if kind == "b14":
        return pc + (_sx(w >> 5 & 0x3FFF, 14) << 2)
    raise ValueError(f"{w:08x} is not PC-relative")


def pcrel_encode(w: int, pc: int, dest: int) -> int:
    """`w` with its distance changed so that at `pc` it reaches `dest`; raises ValueError when out of range."""
    kind = pcrel_kind(w)
    if kind in ("adr", "adrp"):
        imm = ((dest & ~0xFFF) - (pc & ~0xFFF)) >> 12 if kind == "adrp" else dest - pc
        bits, out = 21, (w & ~0x60FFFFE0) | (imm & 3) << 29 | (imm >> 2 & 0x7FFFF) << 5
    elif kind in ("b", "bl"):
        imm = (dest - pc) >> 2
        bits, out = 26, (w & 0xFC000000) | (imm & 0x3FFFFFF)
    elif kind in ("b19", "literal"):
        imm = (dest - pc) >> 2
        bits, out = 19, (w & ~0xFFFFE0) | (imm & 0x7FFFF) << 5
    elif kind == "b14":
        imm = (dest - pc) >> 2
        bits, out = 14, (w & ~0x7FFE0) | (imm & 0x3FFF) << 5
    else:
        raise ValueError(f"{w:08x} is not PC-relative")
    if not -(1 << (bits - 1)) <= imm < 1 << (bits - 1):
        raise ValueError(f"distance {dest - pc:#x} does not fit in {kind}")
    if pcrel_dest(out, pc) != (dest & ~0xFFF if kind == "adrp" else dest):
        raise ValueError(f"{dest:#x} is not reachable by {kind} from {pc:#x}")
    return out


def is_add_imm(w: int) -> bool:
    return w & 0xFFC00000 == 0x91000000          # 64-bit add, immediate, no shift


def is_mem_uimm(w: int) -> bool:
    return w & 0x3B000000 == 0x39000000          # load/store, unsigned scaled immediate


def mem_scale(w: int) -> int:
    size = w >> 30
    return 4 if (w >> 26 & 1) and (w >> 23 & 1) and size == 0 else size


def lo12_of(w: int) -> int | None:
    """The byte offset an add or load/store adds to a page address."""
    imm = w >> 10 & 0xFFF
    if is_add_imm(w):
        return imm
    if is_mem_uimm(w):
        return imm << mem_scale(w)
    return None


def written(w: int) -> set[int]:
    """The general registers a data-processing or load instruction writes (not the base of a writeback form)."""
    cls = w >> 25 & 0xF
    if cls & 5 == 4:                             # load/store
        if w >> 26 & 1:
            return set()                         # vector register
        if w >> 27 & 7 == 5:                     # pair
            if w >> 5 & 31 == 31:
                return set()                     # an epilogue; the code after its return still has the old value
            return {w & 31, w >> 10 & 31} if w >> 22 & 1 else set()
        return {w & 31} if w >> 22 & 3 else set()
    return {w & 31} if cls in (8, 9) or cls & 7 == 5 else set()


def normalize(words: list[int]) -> list[tuple[int, bool]]:
    """Each instruction with the bits that change when code or data moves cleared, and whether anything was cleared.

    A low-12-bit offset counts as movable only when it completes an adrp of the same window. A structure field offset
    stays in the comparison: a different one means a different layout.
    """
    out: list[tuple[int, bool]] = []
    page_regs: set[int] = set()
    for w in words:
        kind = pcrel_kind(w)
        if kind in ("adr", "adrp"):
            out.append((w & 0x9F00001F, True))
            if kind == "adrp":
                page_regs.add(w & 31)
            continue
        if kind in ("b", "bl"):
            out.append((w & 0xFC000000, True))
            if kind == "bl":
                page_regs -= set(range(19))        # caller-saved registers do not survive a call
            continue
        if kind == "literal":
            out.append((w & ~0xFFFFE0, True))
            continue
        if (is_add_imm(w) or is_mem_uimm(w)) and w >> 5 & 31 in page_regs:
            out.append((w & ~0x3FFC00, True))
        else:
            out.append((w, False))
        copied = w & 0xFFE0FFE0 == 0xAA0003E0 and w >> 16 & 31 in page_regs     # mov Xd, Xm
        page_regs -= written(w)
        if copied:
            page_regs.add(w & 31)
    return out


# ---- files ----

@dataclass
class Region:
    file_start: int
    size: int
    va: int


@dataclass
class Image:
    """A dyld shared cache file or a (fat) Mach-O: its bytes, and the executable regions with their addresses."""
    path: Path
    data: bytes
    regions: list[Region]

    @classmethod
    def load(cls, path: Path, slice_of: int | None = None, arch: tuple[int, int] | None = None) -> "Image":
        """`slice_of` picks the fat slice that holds that offset, `arch` the one of that CPU type and subtype."""
        data = path.read_bytes()
        if data[:7] == b"dyld_v1":
            off, count = struct.unpack_from("<II", data, 0x10)
            regions = []
            for i in range(count):
                va, size, file_off, _maxp, initp = struct.unpack_from("<QQQII", data, off + 32 * i)
                if initp & 4:
                    regions.append(Region(file_off, size, va))
        else:
            start = cls._slice(path, data, slice_of, arch)
            regions = cls._macho_regions(path, data, start)
        if not regions:
            raise InputError(f"{path}: no executable region")
        return cls(path, data, sorted(regions, key=lambda r: r.file_start))

    @staticmethod
    def fat_slices(data: bytes) -> list[tuple[tuple[int, int], int, int]]:
        if data[:4] == b"\xca\xfe\xba\xbe":
            count = struct.unpack_from(">I", data, 4)[0]
            entries = [struct.unpack_from(">IIIII", data, 8 + 20 * i) for i in range(count)]
            return [((c, s & 0xFFFFFF), o, z) for c, s, o, z, _ in entries]
        if data[:4] == b"\xcf\xfa\xed\xfe":
            c, s = struct.unpack_from("<II", data, 4)
            return [((c, s & 0xFFFFFF), 0, len(data))]
        return []

    @classmethod
    def _slice(cls, path: Path, data: bytes, slice_of: int | None, arch: tuple[int, int] | None) -> int:
        for this, off, size in cls.fat_slices(data):
            if (slice_of is not None and off <= slice_of < off + size) or (arch is not None and this == arch):
                return off
        raise InputError(f"{path}: no Mach-O slice for this entry")

    @staticmethod
    def _macho_regions(path: Path, data: bytes, start: int) -> list[Region]:
        if data[start:start + 4] != b"\xcf\xfa\xed\xfe":
            raise InputError(f"{path}: not a 64-bit Mach-O or dyld cache file")
        count = struct.unpack_from("<I", data, start + 16)[0]
        at, regions = start + 32, []
        for _ in range(count):
            cmd, size = struct.unpack_from("<II", data, at)
            if cmd == 0x19:
                va, _vs, fo, fs, _maxp, initp = struct.unpack_from("<QQQQII", data, at + 24)
                if initp & 4 and fs:
                    regions.append(Region(start + fo, fs, va))
            at += size
        return regions

    def region_at(self, off: int) -> Region | None:
        i = bisect.bisect_right([r.file_start for r in self.regions], off) - 1
        return self.regions[i] if i >= 0 and off < self.regions[i].file_start + self.regions[i].size else None

    def va(self, off: int) -> int:
        r = self.region_at(off)
        if r is None:
            raise InputError(f"{self.path.name}: offset {off:#x} is not executable")
        return r.va + off - r.file_start

    def offset(self, va: int) -> int | None:
        for r in self.regions:
            if r.va <= va < r.va + r.size:
                return r.file_start + va - r.va
        return None

    def context(self, off: int, count: int) -> list[tuple[int, bool]]:
        """`count` normalized instructions at `off`, with the page registers set up shortly before them known."""
        lead = min(LEAD, (off - self.region_at(off).file_start) // 4)
        return normalize(self.words(off - 4 * lead, lead + count))[lead:]

    def words(self, off: int, count: int) -> list[int]:
        return list(struct.unpack_from(f"<{count}I", self.data, off))


def find_file(roots: list[Path], name: str, overrides: dict[str, Path]) -> Path:
    if name in overrides:
        return overrides[name]
    if "/" in name or name in (".", ".."):
        raise InputError(f"{name!r} is not a plain file name")
    found: dict[Path, Path] = {}
    for root in roots:
        for pattern in ("{n}", *SEARCH):
            for p in root.glob(pattern.format(n=name)):
                if p.is_file():
                    found.setdefault(p.resolve(), p)
    if len(found) != 1:
        what = "not found" if not found else "found more than once: " + ", ".join(map(str, found))
        raise InputError(f"{name}: {what}; pass --source-file/--target-file {name}=<path>")
    return next(iter(found.values()))


def build_of(roots: list[Path]) -> str | None:
    for root in roots:
        p = root / "System/Library/CoreServices/SystemVersion.plist"
        if p.is_file():
            return plistlib.loads(p.read_bytes()).get("ProductBuildVersion")
    return None


# ---- matching ----

@dataclass
class Match:
    state: str                       # unique, ambiguous, missing, placed
    offset: int | None = None
    score: tuple[int, int] = (0, 0)  # equal instructions, compared instructions
    runner_up: int = 0
    hints: list[tuple[int, int]] = field(default_factory=list)
    near: list[int] = field(default_factory=list)
    twins: int = 0                   # other places of the source build that hold the same code

    def doubt(self) -> str:
        """Why a unique match is not proof of the place; empty when it is."""
        why = []
        if self.score[0] < self.score[1]:
            why.append(f"{self.score[1] - self.score[0]} of {self.score[1]} surrounding instructions differ")
        if self.twins:
            why.append(f"the source build holds the same code at {self.twins} other place{'s' * (self.twins > 1)}")
        return "; ".join(why)


class Relocator:
    def __init__(self, src: Image, dst: Image, confirmed: dict[int, int] | None = None):
        """`confirmed` maps source offsets to the target offsets a person gave for them."""
        self.src, self.dst = src, dst
        self.confirmed = confirmed or {}
        self._keys: dict[bytes, list[int] | None] = {}
        self._cache: dict[tuple[int, int], Match] = {}

    def _find_key(self, key: bytes) -> list[int] | None:
        """Aligned executable offsets of `key` in the target, or None when it is too common to help."""
        if key not in self._keys:
            self._keys[key] = self._search(self.dst, key)
        return self._keys[key]

    @staticmethod
    def _search(image: Image, key: bytes) -> list[int] | None:
        hits: list[int] | None = []
        for r in image.regions:
            at, end = image.data.find(key, r.file_start, r.file_start + r.size), r.file_start + r.size
            while at >= 0 and hits is not None:
                if at % 4 == 0:
                    hits.append(at)
                    if len(hits) > MAX_KEY_HITS:
                        hits = None
                        break
                at = image.data.find(key, at + 1, end)
            if hits is None:
                break
        return hits

    def _twins(self, start: int, want: list[tuple[int, bool]], keys: list[int]) -> int:
        """How many other source offsets hold the code `want` of source offset `start`.

        `keys` are the indexes of the search keys in `want`. Every copy holds all of them, so one search is enough; the
        key with the fewest target hits is tried first. A window whose keys are all too common counts as copied.
        """
        def key(i: int) -> bytes:
            return struct.pack(f"<{RUN}I", *(w for w, _ in want[i:i + RUN]))
        for i in sorted(keys, key=lambda i: len(self._find_key(key(i)) or range(MAX_KEY_HITS + 1))):
            hits = self._search(self.src, key(i))
            if hits is None:
                continue
            count = 0
            for at in (h - 4 * i for h in hits):
                r = self.src.region_at(at) if at >= 0 else None
                if at == start or r is None or at + 4 * len(want) > r.file_start + r.size:
                    continue
                words = self.src.words(at, len(want))
                if all(masked or w == x for (w, masked), x in zip(want, words)) and self.src.context(at, len(want)) == want:
                    count += 1
            return count
        return 1

    def locate(self, off: int, count: int) -> Match:
        """The target offset of the `count` instructions at source offset `off`."""
        if (off, count) in self._cache:
            return self._cache[off, count]
        region = self.src.region_at(off)
        if region is None or off + 4 * count > region.file_start + region.size:
            raise InputError(f"{self.src.path.name}: offset {off:#x} is not executable")
        before = min(WINDOW, (off - region.file_start) // 4)
        after = min(WINDOW, (region.file_start + region.size - off) // 4 - count)
        total = before + count + after
        want = self.src.context(off - 4 * before, total)

        votes: Counter[int] = Counter()
        keys = [i for i in range(total - RUN + 1) if not any(masked for _, masked in want[i:i + RUN])]
        for i in keys:
            for hit in self._find_key(struct.pack(f"<{RUN}I", *(w for w, _ in want[i:i + RUN]))) or ():
                votes[hit - 4 * i] += 1

        scored = []
        for start, _ in votes.most_common(256):
            r = self.dst.region_at(start) if start >= 0 else None
            if r is None or start + 4 * total > r.file_start + r.size:
                continue
            have = self.dst.context(start, total)
            scored.append((sum(a == b for a, b in zip(want, have)), start + 4 * before))
        scored.sort(key=lambda s: (-s[0], s[1]))
        m = self._judge(scored, total)
        if m.state == "unique":
            m.twins = self._twins(off - 4 * before, want, keys)
        self._cache[off, count] = m
        return m

    def place(self, off: int, count: int, new: int) -> Match:
        """A place given by a person, with the score it has."""
        r = self.dst.region_at(new)
        if new % 4 or r is None or new + 4 * count > r.file_start + r.size:
            raise InputError(f"{self.dst.path.name}: {new:#x} is not an executable instruction")
        s = self.src.region_at(off)
        before = min(WINDOW, (off - s.file_start) // 4, (new - r.file_start) // 4)
        after = min(WINDOW, (s.file_start + s.size - off) // 4 - count, (r.file_start + r.size - new) // 4 - count)
        total = before + count + after
        a, b = self.src.context(off - 4 * before, total), self.dst.context(new - 4 * before, total)
        return Match("placed", new, (sum(x == y for x, y in zip(a, b)), total))

    def same_code_between(self, off: int, count: int, lo: int, hi: int) -> list[int]:
        """Target offsets in [lo, hi) that hold the `count` instructions at source offset `off`."""
        want = [w for w, _ in self.src.context(off, count)]
        out = []
        for at in range(lo - lo % 4, hi, 4):
            r = self.dst.region_at(at)
            if r and at + 4 * count <= r.file_start + r.size and [w for w, _ in self.dst.context(at, count)] == want:
                out.append(at)
        return out

    @staticmethod
    def _judge(scored: list[tuple[int, int]], total: int) -> Match:
        hints = [(o, s) for s, o in scored[:5]]
        if not scored or scored[0][0] < MIN_SCORE * total:
            return Match("missing", None, (scored[0][0] if scored else 0, total), 0, hints)
        best, off = scored[0]
        second = scored[1][0] if len(scored) > 1 else 0
        if second == best:
            return Match("ambiguous", None, (best, total), second, [(o, s) for s, o in scored if s == best])
        return Match("unique", off, (best, total), second, hints)

    # -- addresses reached by PC-relative instructions --

    def _references(self, dest: int, around: int, kinds: tuple[str, ...]):
        """Source offsets near `around` whose instruction (or adrp + add/load pair) reaches `dest`, nearest first."""
        r = self.src.region_at(around)
        lo = max(r.file_start, around - XREF_REACH)
        hi = min(r.file_start + r.size, around + XREF_REACH)
        words = self.src.words(lo, (hi - lo) // 4)
        found = []
        for i, w in enumerate(words):
            kind = pcrel_kind(w)
            if kind not in kinds:
                continue
            at = lo + 4 * i
            d = pcrel_dest(w, self.src.va(at)) if kind != "adrp" else None
            if kind == "adrp":
                if pcrel_dest(w, self.src.va(at)) != dest & ~0xFFF:
                    continue
                pair = adrp_pair(words[i:i + PAIR_REACH + 1])
                if pair is None:
                    continue
                d = (dest & ~0xFFF) + pair[1]
            if d == dest:
                found.append(at)
        return sorted(found, key=lambda a: abs(a - around))

    def map_address(self, dest: int, around: int, kinds: tuple[str, ...], skip: range = range(0)) -> tuple[int | None, str]:
        """The target address of source address `dest`, read from relocated references outside `skip`.

        The second value is the reason when the address is unknown, or what a person has to check when it was read only
        from references whose own place is in doubt.
        """
        sure: Counter[int] = Counter()
        weak: dict[int, str] = {}
        for at in [a for a in self._references(dest, around, kinds) if a not in skip][:12]:
            m = self.locate(at, 1)
            if m.state != "unique" or pcrel_kind(self.dst.words(m.offset, 1)[0]) not in kinds:
                continue
            formed = formed_address(self.dst, m.offset)
            if formed is None:
                continue
            new = formed[0]
            if m.doubt():
                weak.setdefault(new, f"address taken from the reference at {at:#x}, where {m.doubt()}")
                continue
            sure[new] += 1
            if sum(sure.values()) == 3:
                break
        seen = sure or weak
        if not seen:
            return None, f"no relocatable reference to {dest:#x}"
        if len(seen) > 1:
            return None, f"references to {dest:#x} disagree in the target"
        new = next(iter(seen))
        return new, "" if sure else weak[new]

    def map_code(self, dest: int, moved: int | None = None) -> tuple[int | None, str]:
        """The target address of code in this file; `moved` is the distance the entry that branches there has moved."""
        off = self.src.offset(dest)
        if off is None:
            return None, f"branch destination {dest:#x} is outside this file"
        if off in self.confirmed:
            return self.dst.va(self.confirmed[off]), ""
        m = self.locate(off, 1)
        if m.state != "unique":
            return None, f"branch destination {off:#x} is {m.state} in the target"
        notes = [f"at the branch destination {off:#x}, {m.doubt()}"] if m.doubt() else []
        if moved is not None and m.offset - off != moved:
            notes.append(f"branch destination moved by {m.offset - off:#x}, the entry by {moved:#x}")
        return self.dst.va(m.offset), "; ".join(notes)

    def same_destination(self, off: int, new: int, skip: range) -> str:
        """Whether the instructions at source `off` and target `new`, equal but for their distance, reach the same thing.

        Returns what a person has to check; empty when another reference, the code at the destination, an equal
        constant or a person's own reading confirms it.
        """
        old_at, new_at = formed_address(self.src, off), formed_address(self.dst, new)
        reasons = []
        if old_at is None or new_at is None:
            reasons.append("the address the instruction to replace reaches cannot be read")
        else:
            kind = pcrel_kind(self.src.words(off, 1)[0])
            kinds = {"bl": ("bl", "b"), "b": ("bl", "b"), "adr": ("adr",), "literal": ("literal",)}.get(kind, ("adrp",))
            ways = [lambda: self.map_address(old_at[0], off, kinds, skip)]
            if kind in ("b", "bl"):
                ways.append(lambda: self.map_code(old_at[0]))
            elif (value := loaded_constant(self.src, *old_at)) is not None and value == loaded_constant(self.dst, *new_at):
                return ""
            for way in ways:
                expected, why = way()
                if expected == new_at[0]:
                    return ""
                if expected is not None and not why:
                    return "the instruction to replace reaches another address than in the source"
                reasons.append(why)
        return "" if self.confirmed.get(off) == new else "cannot confirm what the instruction to replace reaches: " + "; ".join(reasons)


def formed_address(image: Image, off: int) -> tuple[int, int] | None:
    """(address, offset of the instruction that completes it) for the instruction at `off`: a branch, adr or literal load,
    an adrp with its add or load/store, or such an add or load/store."""
    r = image.region_at(off)
    word = image.words(off, 1)[0]
    kind = pcrel_kind(word)
    if kind is not None and kind != "adrp":
        return pcrel_dest(word, image.va(off)), off
    end = r.file_start + r.size
    starts = [off] if kind == "adrp" else range(off - 4, max(r.file_start, off - 4 * PAIR_REACH) - 4, -4)
    for at in starts:
        if at < r.file_start:
            break
        w = image.words(at, 1)[0]
        if pcrel_kind(w) != "adrp" or kind is None and w & 31 != word >> 5 & 31:
            continue
        pair = adrp_pair(image.words(at, min(PAIR_REACH + 1, (end - at) // 4)))
        if pair is None or kind is None and at + 4 * pair[0] != off:
            return None
        return pcrel_dest(w, image.va(at)) + pair[1], at + 4 * pair[0]
    return None


def loaded_constant(image: Image, address: int, off: int) -> bytes | None:
    """The bytes the load at `off` reads from `address`, when they lie in an executable region and so never change."""
    w = image.words(off, 1)[0]
    is_load = w >> 22 & 1 or not w >> 26 & 1 and w >> 23 & 1
    at = image.offset(address)
    if not is_mem_uimm(w) or not is_load or at is None or image.region_at(at + (1 << mem_scale(w)) - 1) is None:
        return None
    return image.data[at:at + (1 << mem_scale(w))]


def adrp_pair(words: list[int]) -> tuple[int, int] | None:
    """(index, low 12 bits) of the add or load/store that completes the adrp in words[0]."""
    reg = words[0] & 31
    for i, w in enumerate(words[1:], 1):
        kind = pcrel_kind(w)
        if (is_add_imm(w) or is_mem_uimm(w)) and w >> 5 & 31 == reg:
            return i, lo12_of(w)
        if kind in ("adr", "adrp") and w & 31 == reg or kind in ("b", "bl"):
            return None
    return None


def with_lo12(w: int, lo12: int) -> int:
    scale = 0 if is_add_imm(w) else mem_scale(w)
    if lo12 & ((1 << scale) - 1):
        raise ValueError(f"offset {lo12:#x} is not aligned for this access")
    return (w & ~0x3FFC00) | (lo12 >> scale) << 10


@dataclass
class Result:
    fixup: Fixup
    match: Match
    new: Fixup | None = None
    review: list[str] = field(default_factory=list)
    reencoded: int = 0
    blocked: bool = False            # an instruction could not be encoded, so there is no new entry

    @property
    def clean(self) -> bool:
        return self.new is not None and not self.review


def relocate(rel: Relocator, f: Fixup, place: int | None = None) -> Result:
    count = len(f.original) // 4
    if rel.src.data[f.offset:f.offset + len(f.original)] != f.original:
        raise InputError(f"{f.name}+{f.offset:x}: the source file does not hold the original bytes; wrong source build?")
    m = rel.locate(f.offset, count) if place is None else rel.place(f.offset, count, place)
    res = Result(f, m)
    if m.offset is None:
        return res
    if m.state != "placed" and m.doubt():
        res.review.append(m.doubt())
    if m.offset % KERNEL_PAGE + 4 * count > KERNEL_PAGE:
        res.review.append("crosses a 16 KiB page, which the kernel rejects")

    old = list(struct.unpack(f"<{count}I", f.original))
    repl = list(struct.unpack(f"<{count}I", f.replacement))
    now = rel.dst.words(m.offset, count)
    was, has = rel.src.context(f.offset, count), rel.dst.context(m.offset, count)
    if any(was[i] != has[i] for i in range(count) if repl[i] != old[i]):
        res.review.append("the instructions to replace differ")
    else:
        skip = range(f.offset, f.offset + 4 * count)
        for i in range(count):
            if repl[i] != old[i] and was[i][1]:
                why = rel.same_destination(f.offset + 4 * i, m.offset + 4 * i, skip)
                if why:
                    res.review.append(f"instruction {i}: {why}")

    def block(i: int, why: str) -> None:
        res.review.append(f"instruction {i}: {why}")
        res.blocked = True

    pc, new_pc, out = rel.src.va(f.offset), rel.dst.va(m.offset), list(repl)
    lead = min(LEAD, (f.offset - rel.src.region_at(f.offset).file_start) // 4)
    patched = normalize(rel.src.words(f.offset - 4 * lead, lead) + repl)[lead:]
    completed: dict[int, int] = {}       # index of an add/load -> its new low 12 bits
    for i, w in enumerate(repl):
        at, new_at = pc + 4 * i, new_pc + 4 * i
        kind = pcrel_kind(w)
        pair = adrp_pair(repl[i:]) if kind == "adrp" else None
        if i in completed:
            try:
                out[i] = with_lo12(w, completed[i])
            except ValueError as e:
                block(i, str(e))
                continue
        elif w == old[i] and (pair is None or repl[i:i + pair[0] + 1] == old[i:i + pair[0] + 1]):
            out[i] = now[i]              # an instruction the entry keeps is the one the target has
        elif kind is None:
            if patched[i][1]:
                block(i, "changes the low 12 bits of an address whose adrp is outside the entry")
        else:
            note = ""
            if kind == "adrp":
                if pair is None:
                    block(i, "adrp without its low 12 bits in the same entry")
                    continue
                dest, note = rel.map_address(pcrel_dest(w, at) + pair[1], f.offset, ("adrp",))
                if dest is not None:
                    completed[i + pair[0]] = dest & 0xFFF
            elif kind in ("adr", "literal"):
                dest, note = rel.map_address(pcrel_dest(w, at), f.offset, (kind,))
            elif kind == "bl":
                dest, note = rel.map_address(pcrel_dest(w, at), f.offset, ("bl", "b"))
            elif 0 <= pcrel_dest(w, at) - pc < 4 * count:
                continue                 # stays inside the entry
            else:
                dest, note = rel.map_code(pcrel_dest(w, at), m.offset - f.offset)
            if dest is None:
                block(i, note)
                continue
            if note:
                res.review.append(f"instruction {i}: {note}")
            try:
                out[i] = pcrel_encode(w, new_at, dest)
            except ValueError as e:
                block(i, str(e))
        res.reencoded += out[i] != w
    if res.blocked:
        return res
    res.new = Fixup(f.name, m.offset, struct.pack(f"<{count}I", *now), struct.pack(f"<{count}I", *out))
    return res


def add_neighbour_hints(rel: Relocator, results: list[Result]) -> None:
    """For entries of one file that were not found: the same instructions where the entries around them have moved to."""
    known = sorted((r.fixup.offset, r.match.offset - r.fixup.offset) for r in results if r.match.offset is not None)
    for r in results:
        if r.match.offset is not None or not known:
            continue
        off = r.fixup.offset
        below = [d for o, d in known if o < off][-1:]
        above = [d for o, d in known if o > off][:1]
        moves = below + above
        r.match.near = rel.same_code_between(off, len(r.fixup.original) // 4,
                                             off + min(moves) - NEAR, off + max(moves) + NEAR)[:16]


def relocate_all(fixups: list[Fixup], source, target, places: dict[tuple[str, int], int] | None = None) -> list[Result]:
    """`source` and `target` map a file name to its path; `places` holds the places a person gave."""
    places = places or {}
    unknown = set(places) - {(f.name, o) for f in fixups for o in f.confirmable()}
    if unknown:
        raise InputError("a place is given for no entry and no branch destination: " + ", ".join(f"{n}+{o:x}" for n, o in sorted(unknown)))
    results: dict[int, Result] = {}
    for name in dict.fromkeys(f.name for f in fixups):
        mine = [(i, f) for i, f in enumerate(fixups) if f.name == name]
        src_path, dst_path = source(name), target(name)
        first = mine[0][1].offset
        src = Image.load(src_path, slice_of=first)
        arch = next((a for a, o, z in Image.fat_slices(src.data) if o <= first < o + z), None)
        rel = Relocator(src, Image.load(dst_path, arch=arch), {o: new for (n, o), new in places.items() if n == name})
        for i, f in mine:
            results[i] = relocate(rel, f, places.get((f.name, f.offset)))
        add_neighbour_hints(rel, [results[i] for i, _ in mine])
    ordered = [results[i] for i in range(len(fixups))]
    taken: dict[tuple[str, int], int] = {}
    for i, r in enumerate(ordered):
        if r.new is None:
            continue
        for at in range(r.new.offset, r.new.offset + len(r.new.original), 4):
            other = taken.setdefault((r.new.name, at), i)
            if other != i:
                r.review.append(f"lands on the same instructions as entry {other}")
    return ordered


# ---- output ----

def report(results: list[Result], source_build: str | None, target_build: str | None) -> dict:
    """Offsets, scores and digests; no instruction of either build."""
    entries = []
    for i, r in enumerate(results):
        m = r.match
        e = {"index": i, "file": r.fixup.name, "source_offset": f"{r.fixup.offset:x}", "state": m.state,
             "score": f"{m.score[0]}/{m.score[1]}", "runner_up": m.runner_up, "review": r.review}
        if m.offset is not None:
            e |= {"target_offset": f"{m.offset:x}", "moved_by": f"{m.offset - r.fixup.offset:#x}"}
        else:
            e["candidates"] = [{"offset": f"{o:x}", "score": s} for o, s in m.hints[:8]]
            e["same_code_near_neighbours"] = [f"{o:x}" for o in m.near]
        if r.new is not None:
            e |= {"original_changed": r.new.original != r.fixup.original, "reencoded": r.reencoded,
                  "entry_sha256": hashlib.sha256(r.new.format().encode()).hexdigest()}
        entries.append(e)
    states = Counter(r.match.state for r in results)
    return {"source_build": source_build, "target_build": target_build,
            "summary": {"entries": len(results), "clean": sum(r.clean for r in results),
                        **{s: states[s] for s in ("unique", "placed", "ambiguous", "missing")}},
            "entries": entries}


def draft_board(text: str, results: list[Result], source_build: str, target_build: str) -> str:
    """board.toml text for the target build. Entries a person has to resolve are commented out."""
    # The tables of other builds may hold the same line for a file that did not change.
    cut = re.search(r"^\[os_overrides\.", text, re.M)
    text, rest = (text[:cut.start()], text[cut.start():]) if cut else (text, "")
    todo = 0
    for i, r in enumerate(results):
        old = f'"{r.fixup.format()}",'
        lines = [ln for ln in text.splitlines() if ln.strip() == old]
        if len(lines) != 1:
            raise InputError(f"board.toml does not hold entry {i} on one line of its own")
        indent = lines[0][:len(lines[0]) - len(lines[0].lstrip())]
        if r.clean:
            new = f'{indent}"{r.new.format()}",'
        else:
            todo += 1
            why = "; ".join(r.review) or f"{r.match.state} in the target"
            new = f"{indent}# TODO entry {i} ({r.fixup.name}+{r.fixup.offset:x}): {why}"
            if r.new is not None:
                new += f'\n{indent}# "{r.new.format()}",'
        text = text.replace(lines[0], new)
    profile = re.search(r'^os_profile = "(.+)"$', text, re.M)
    if profile and source_build in profile[1]:
        text = text.replace(f'"{profile[1]}"', f'"{profile[1].replace(source_build, target_build)}"')
    head = (f"# DRAFT for {target_build}, generated by scripts/relocate_text_fixups.py from the {source_build} entries.\n"
            f"# {todo} of {len(results)} text fixups need a person. Offsets named in the comments below are those of {source_build}.\n"
            "# Not tested on a device. Do not commit: the drafts belong in a local output directory.\n")
    return head + text + rest


# Values of an OS profile that belong to one build and cannot be derived from its system files.
PROFILE_PINS = ("url", "kernelcache_sha256", "early_security_init", "boot-uuid", "apfs-preboot-uuid", "os_volume_uuid",
                "os_image_sha256", "systemos_volume_uuid", "systemos_image_sha256", "app_volume_uuid",
                "app_image_sha256", "root_match_volume_uuid")


def draft_profile(text: str, source_build: str, target_build: str) -> str:
    """UniXNU profile.toml text for the target build with every value that must be measured again set to TODO."""
    out = []
    for line in text.splitlines():
        m = re.match(r'\s*"?([\w-]+)"?\s*=\s*"', line)
        if m and m[1] in PROFILE_PINS:
            line = line[:line.index("=")] + f'= "TODO-{target_build}"'
        elif m and m[1] in ("name", "build") and source_build in line:
            line = line.replace(source_build, target_build)
        out.append(line)
    return (f"# DRAFT for {target_build}: replace every TODO value; none of the {source_build} pins applies.\n"
            + "\n".join(out) + "\n")


def load_places(path: Path, source_build: str, target_build: str | None, extra: list[str]) -> dict[tuple[str, int], int]:
    """The places confirmed for this pair of builds; those of another source build have offsets of other files."""
    given = dict(tomllib.loads(path.read_text()).get(source_build, {}).get(target_build, {})) if path.is_file() else {}
    for v in extra:
        key, _, new = v.partition("=")
        given[key] = new
    out = {}
    for key, new in given.items():
        name, _, old = key.rpartition("+")
        try:
            out[name, int(old, 16)] = int(new, 16)
        except ValueError as e:
            raise InputError(f"expected NAME+OLD=NEW with hex offsets, got {key}={new}") from e
    return out


def _pairs(values: list[str]) -> dict[str, Path]:
    out = {}
    for v in values:
        name, sep, path = v.partition("=")
        if not sep or not name or not path:
            raise InputError(f"expected NAME=PATH, got {v!r}")
        out[name] = Path(path)
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", type=Path, default=BOARD_TOML)
    ap.add_argument("--source-root", type=Path, action="append", default=[], help="files of the build board.toml describes; repeatable")
    ap.add_argument("--target-root", type=Path, action="append", default=[], help="files of the new build; repeatable")
    ap.add_argument("--source-file", action="append", default=[], metavar="NAME=PATH")
    ap.add_argument("--target-file", action="append", default=[], metavar="NAME=PATH")
    ap.add_argument("--place", action="append", default=[], metavar="NAME+OLD=NEW", help="a place a person confirmed; hex offsets")
    ap.add_argument("--places", type=Path, default=PLACES_TOML, help="confirmed places per source and target build")
    ap.add_argument("--target-build", help="defaults to the ProductBuildVersion of the target root")
    ap.add_argument("--report", type=Path, help="write the JSON report here")
    ap.add_argument("--draft-dir", type=Path, help="write board.<build>.toml, and profile.<build>.toml with --os-profile")
    ap.add_argument("--os-profile", type=Path, help="UniXNU profile.toml of the current build")
    args = ap.parse_args(argv)
    try:
        text = args.board.read_text()
        board = tomllib.loads(text)
        fixups = [Fixup.parse(t) for t in board["payload"]["text_fixups"]]
        source_build = board["board"]["os_profile"].rsplit("-", 1)[-1]
        found = build_of(args.source_root)
        if found and found != source_build:
            raise InputError(f"the source root is {found}, board.toml describes {source_build}")
        target_build = args.target_build or build_of(args.target_root)
        if args.draft_dir and not re.fullmatch(r"\d\d[A-Z]\d+[a-z]?", target_build or ""):
            raise InputError("the target build is unknown or malformed; pass --target-build")
        src_files, dst_files = _pairs(args.source_file), _pairs(args.target_file)
        results = relocate_all(fixups, lambda n: find_file(args.source_root, n, src_files),
                               lambda n: find_file(args.target_root, n, dst_files),
                               load_places(args.places, source_build, target_build, args.place))
        rep = report(results, source_build, target_build)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(rep, indent=2) + "\n")
        if args.draft_dir:
            args.draft_dir.mkdir(parents=True, exist_ok=True)
            (args.draft_dir / f"board.{target_build}.toml").write_text(draft_board(text, results, source_build, target_build))
            if args.os_profile:
                (args.draft_dir / f"profile.{target_build}.toml").write_text(
                    draft_profile(args.os_profile.read_text(), source_build, target_build))
    except (InputError, OSError, KeyError, tomllib.TOMLDecodeError) as e:
        print(f"relocate_text_fixups: {e}", file=sys.stderr)
        return 2
    for e in rep["entries"]:
        where = f"-> {e['target_offset']} ({e['moved_by']})" if "target_offset" in e else \
            "candidates " + " ".join(f"{c['offset']}({c['score']})" for c in e["candidates"]) + \
            "; near neighbours " + " ".join(e["same_code_near_neighbours"])
        print(f"{e['index']:2} {e['file']:<28} {e['source_offset']:>8} {e['state']:<9} {e['score']:>7} next {e['runner_up']:<3} {where}")
        for r in e["review"]:
            print(f"     review: {r}")
    print(f"{source_build} -> {target_build}: {rep['summary']}")
    return 0 if all(r.clean for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
