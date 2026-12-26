#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Relocation of signed-text fixups, on made-up dyld cache and Mach-O files (no code of any real build)."""
from __future__ import annotations

import json
import random
import re
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import relocate_text_fixups as rtf  # noqa: E402

TEXT = 0x4000          # file offset of the code in every fake file
OLD_VA, NEW_VA = 0x180000000, 0x190000000
NOP = 0xD503201F


def bl(pc: int, dest: int) -> int:
    return rtf.pcrel_encode(0x94000000, pc, dest)


def adrp(pc: int, dest: int, reg: int) -> int:
    return rtf.pcrel_encode(0x90000000 | reg, pc, dest)


def add(reg: int, lo12: int) -> int:
    return 0x91000000 | lo12 << 10 | reg << 5 | reg


def body(seed: int, count: int) -> list[int]:
    """Position-independent instructions: `movz wN, #imm`, different for every seed."""
    rnd = random.Random(seed)
    return [0x52800000 | rnd.randrange(1 << 16) << 5 | rnd.randrange(9, 16) for _ in range(count)]


def cache_file(words: list[int], va: int) -> bytes:
    head = bytearray(TEXT)
    head[:16] = b"dyld_v1  arm64e\0"
    struct.pack_into("<II", head, 0x10, 0x100, 1)
    struct.pack_into("<QQQII", head, 0x100, va, 4 * len(words), TEXT, 5, 5)
    return bytes(head) + struct.pack(f"<{len(words)}I", *words)


def macho_file(words: list[int], va: int, fat: bool) -> bytes:
    size = TEXT + 4 * len(words)
    seg = struct.pack("<II16sQQQQIIII", 0x19, 72, b"__TEXT", va - TEXT, size, 0, size, 5, 5, 0, 0)
    head = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x80000002, 2, 1, len(seg), 0, 0) + seg
    thin = head.ljust(TEXT, b"\0") + struct.pack(f"<{len(words)}I", *words)
    if not fat:
        return thin
    other = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x80000009, 2, 0, 0, 0, 0)
    table = struct.pack(">II", 0xCAFEBABE, 2) + struct.pack(">5I", 0x100000C, 0x80000009, 0x1000, len(other), 12) \
        + struct.pack(">5I", 0x100000C, 0x80000002, 0x4000, len(thin), 14)
    return table.ljust(0x1000, b"\0") + other.ljust(0x3000, b"\0") + thin


class Case(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def images(self, old: list[int], new: list[int]) -> rtf.Relocator:
        paths = []
        for name, words, va in (("old", old, OLD_VA), ("new", new, NEW_VA)):
            p = self.dir / name
            p.write_bytes(cache_file(words, va))
            paths.append(rtf.Image.load(p))
        return rtf.Relocator(*paths)

    @staticmethod
    def fixup(old: list[int], index: int, repl: list[int]) -> rtf.Fixup:
        n = len(repl)
        return rtf.Fixup("f", TEXT + 4 * index, struct.pack(f"<{n}I", *old[index:index + n]), struct.pack(f"<{n}I", *repl))


class EncodingTests(unittest.TestCase):
    def test_round_trip_of_every_pc_relative_form(self) -> None:
        pc = 0x180010000
        for word, dest in ((0x94000000, pc - 0x7000000), (0x14000000, pc + 0x40), (0x54000001, pc - 0x80), (0xB5000014, pc + 0xAC),
                           (0x37000008, pc + 0x24), (0x90000001, 0x1F0345000), (0x10000003, pc + 0x1235)):
            with self.subTest(f"{word:08x}"):
                out = rtf.pcrel_encode(word, pc, dest)
                self.assertEqual(rtf.pcrel_dest(out, pc), dest)

    def test_out_of_range_is_refused(self) -> None:
        for word, dest in ((0x94000000, 1 << 28), (0x37000008, 1 << 16), (0x54000001, 1 << 21), (0x14000000, 2)):
            with self.subTest(f"{word:08x}"), self.assertRaises(ValueError):
                rtf.pcrel_encode(word, 0, dest)

    def test_only_offsets_of_a_page_address_are_masked(self) -> None:
        field = 0xF9400C08                                  # ldr x8, [x0, #0x18]
        self.assertEqual(rtf.normalize([field]), [(field, False)])
        self.assertTrue(rtf.normalize([0x90000000, field])[1][1])
        self.assertTrue(rtf.normalize([0x90000001, 0xAA0103E0, field])[2][1], "a copied page address")
        self.assertFalse(rtf.normalize([0x90000000, 0xD2800000, field])[2][1], "x0 was overwritten")
        self.assertFalse(rtf.normalize([0x90000000, 0x94000000, field])[2][1], "x0 does not survive a call")


class LocateTests(Case):
    def test_moved_code_is_found_once(self) -> None:
        old = body(1, 400)
        rel = self.images(old, body(2, 77) + old + body(3, 50))
        res = rtf.relocate(rel, self.fixup(old, 200, [NOP]))
        self.assertTrue(res.clean, res.review)
        self.assertEqual((res.match.state, res.new.offset), ("unique", TEXT + 4 * 277))
        self.assertEqual(res.new.original, res.fixup.original)

    def test_equal_copies_are_ambiguous(self) -> None:
        old = body(1, 200)
        res = rtf.relocate(self.images(old, old + body(2, 60) + old), self.fixup(old, 100, [NOP]))
        self.assertEqual(res.match.state, "ambiguous")
        self.assertIsNone(res.new)
        self.assertEqual([o for o, _ in res.match.hints], [TEXT + 400, TEXT + 4 * 360])

    def test_code_the_source_holds_twice_needs_a_person(self) -> None:
        old = body(1, 200) + body(2, 60) + body(1, 200)
        new = body(3, 200) + body(2, 60) + body(1, 200)             # the entry's own copy was recompiled, the other was not
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [NOP]))
        self.assertEqual((res.match.state, res.match.score), ("unique", (97, 97)))
        self.assertFalse(res.clean)
        self.assertEqual(res.review, ["the source build holds the same code at 1 other place"])

    def test_absent_code_is_missing(self) -> None:
        old = body(1, 200)
        res = rtf.relocate(self.images(old, body(9, 300)), self.fixup(old, 100, [NOP]))
        self.assertEqual((res.match.state, res.new, res.clean), ("missing", None, False))

    def test_a_partial_match_needs_a_person(self) -> None:
        old = body(1, 200)
        new = old[:110] + body(7, 5) + old[115:]
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [NOP]))
        self.assertEqual(res.match.state, "unique")
        self.assertIsNotNone(res.new)
        self.assertRegex(res.review[0], "5 of 97 surrounding")

    def test_changed_original_is_reported_even_at_a_given_place(self) -> None:
        old = body(1, 200)
        new = old[:100] + [0x52800009] + old[101:]
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [NOP]), place=TEXT + 400)
        self.assertEqual(res.match.state, "placed")
        self.assertIn("the instructions to replace differ", res.review)

    def test_wrong_source_build_is_refused(self) -> None:
        old = body(1, 200)
        f = rtf.Fixup("f", TEXT + 400, b"\1\2\3\4", b"\1\2\3\5")
        with self.assertRaisesRegex(rtf.InputError, "wrong source build"):
            rtf.relocate(self.images(old, old), f)

    def test_an_entry_across_a_page_is_reported(self) -> None:
        old = body(1, 5000)
        rel = self.images(old, body(2, 95) + old)
        res = rtf.relocate(rel, self.fixup(old, 4000, [NOP, NOP]))       # 4095 is the last instruction of a page
        self.assertIn("crosses a 16 KiB page, which the kernel rejects", res.review)

    def test_neighbours_point_at_recompiled_code(self) -> None:
        old = body(1, 1000)
        new = body(2, 40) + old[:400] + body(5, 90) + [old[450]] + body(6, 109) + old[600:]
        paths = {}
        for name, words, va in (("old", old, OLD_VA), ("new", new, NEW_VA)):
            paths[name] = self.dir / name
            paths[name].write_bytes(cache_file(words, va))
        fixups = [self.fixup(old, i, [NOP]) for i in (200, 450, 800)]
        res = rtf.relocate_all(fixups, lambda n: paths["old"], lambda n: paths["new"])
        self.assertEqual([r.match.state for r in res], ["unique", "missing", "unique"])
        self.assertEqual(res[1].match.near, [TEXT + 4 * 530])
        res = rtf.relocate_all(fixups, lambda n: paths["old"], lambda n: paths["new"], {("f", TEXT + 1800): TEXT + 4 * 530})
        self.assertEqual((res[1].match.state, res[1].clean), ("placed", True))
        with self.assertRaisesRegex(rtf.InputError, "for no entry"):
            rtf.relocate_all(fixups, lambda n: paths["old"], lambda n: paths["new"], {("f", 4): 8})


class ReencodeTests(Case):
    """The entry in the first function is encoded from the second; the third reaches what the first does."""

    def build(self, shift: int, va: int, moved: int) -> list[int]:
        words = body(20 + shift, shift) + body(1, 800)
        def pc(i: int) -> int:
            return va + 4 * i
        a, b = shift + 100, shift + 400
        for i in (a, shift + 600):
            words[i] = bl(pc(i), va + 0x7000000 + moved)
            words[i + 1] = adrp(pc(i + 1), va + 0x30000 + moved, 1)
            words[i + 2] = add(1, 0x10)
        words[b] = bl(pc(b), va + 0x7100000 + moved)
        words[b + 1] = adrp(pc(b + 1), va + 0x50000 + moved, 1)
        words[b + 2] = add(1, (0x20 + moved) & 0xFFF)
        return words

    def test_call_and_address_of_another_site(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        pc = OLD_VA + 400
        f = self.fixup(old, 100, [bl(pc, OLD_VA + 0x7100000), adrp(pc + 4, OLD_VA + 0x50000, 1), add(1, 0x20)])
        res = rtf.relocate(self.images(old, new), f)
        self.assertTrue(res.clean, res.review)
        w = struct.unpack("<3I", res.new.replacement)
        at = NEW_VA + 4 * 133
        self.assertEqual(rtf.pcrel_dest(w[0], at), NEW_VA + 0x7100000 + 0x3458)
        self.assertEqual(rtf.pcrel_dest(w[1], at + 4) + (w[2] >> 10 & 0xFFF), NEW_VA + 0x50000 + 0x3458 + 0x20)
        self.assertEqual(res.new.original, struct.pack("<3I", *new[133:136]))

    def new_call(self, old: list[int], new: list[int]) -> rtf.Result:
        return rtf.relocate(self.images(old, new), self.fixup(old, 100, [bl(OLD_VA + 400, OLD_VA + 0x7100000)]))

    def test_an_address_from_a_changed_reference_needs_a_person(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        new[443:449] = body(8, 6)
        new[433] = bl(NEW_VA + 4 * 433, NEW_VA + 0x7200000)         # the only reference calls another function now
        res = self.new_call(old, new)
        self.assertFalse(res.clean)
        self.assertRegex(" ".join(res.review), "address taken from the reference at 0x4640, where 6 of 97")

    def test_an_address_from_code_the_source_holds_twice_needs_a_person(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        copy = old[340:460]
        copy[60] = bl(OLD_VA + 4 * 860, OLD_VA + 0x7300000)         # the same code around a call of another function
        res = self.new_call(old + copy, new)
        self.assertFalse(res.clean)
        self.assertRegex(" ".join(res.review), "address taken from the reference .* 1 other place")

    def test_a_reference_that_is_no_longer_a_call_is_skipped(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        new[433] = 0x52800009
        res = self.new_call(old, new)
        self.assertEqual((res.match.state, res.new), ("unique", None))
        self.assertRegex(" ".join(res.review), "no relocatable reference")

    def test_a_replaced_call_must_reach_the_same_function(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        f = self.fixup(old, 100, [NOP])
        self.assertTrue(rtf.relocate(self.images(old, new), f).clean)
        new[133] = bl(NEW_VA + 4 * 133, NEW_VA + 0x7200000)
        for place in (None, TEXT + 4 * 133):
            with self.subTest(place=place):
                res = rtf.relocate(self.images(old, new), f, place)
                self.assertEqual(res.review, ["instruction 0: the instruction to replace reaches another address than in the source"])

    def test_a_replaced_call_without_another_reference(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        res = rtf.relocate(self.images(old, new), self.fixup(old, 400, [NOP]))
        self.assertRegex(res.review[0], "cannot confirm what the instruction to replace reaches")
        for dest, clean in ((200, True), (210, False)):             # inside the file, the called code itself decides
            with self.subTest(dest=dest):
                old[400], new[433] = bl(OLD_VA + 1600, OLD_VA + 800), bl(NEW_VA + 4 * 433, NEW_VA + 4 * (33 + dest))
                self.assertEqual(rtf.relocate(self.images(old, new), self.fixup(old, 400, [NOP])).clean, clean)

    def test_a_replaced_load_of_a_constant(self) -> None:
        old, new = body(1, 400), body(2, 33) + body(1, 400)
        ldr = 0xFD400000 | 1 << 5                                   # ldr d0, [x1, #0]
        for words, va, shift in ((old, OLD_VA, 0), (new, NEW_VA, 33)):
            words[shift + 100] = adrp(va + 4 * (shift + 100), va, 1)
            words[shift + 101] = rtf.with_lo12(ldr, 8 * ((shift + 301) // 2))
        words = old[300:302]
        new[334:336] = words
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [NOP, NOP]))
        self.assertTrue(res.clean, res.review)
        new[335] ^= 0x20
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [NOP, NOP]))
        self.assertEqual(len(res.review), 2)

    def test_an_address_that_does_not_fit_the_access_blocks_the_entry(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458 + 4)
        ldr = rtf.with_lo12(0xF9400021, 0x20)                       # ldr x1, [x1, #0x20]
        res = rtf.relocate(self.images(old, new), self.fixup(old, 101, [adrp(OLD_VA + 404, OLD_VA + 0x50000, 1), ldr]))
        self.assertIsNone(res.new)
        self.assertRegex(" ".join(res.review), "not aligned for this access")

    def test_a_kept_instruction_comes_from_the_target(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        res = rtf.relocate(self.images(old, new), self.fixup(old, 99, [NOP, old[100]]))
        self.assertTrue(res.clean, res.review)
        self.assertEqual(struct.unpack("<2I", res.new.replacement), (NOP, new[133]))

    def test_an_unknown_call_target_blocks_the_entry(self) -> None:
        old, new = self.build(0, OLD_VA, 0), self.build(33, NEW_VA, 0x3458)
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [bl(OLD_VA + 400, OLD_VA + 0x6000000)]))
        self.assertEqual((res.match.state, res.new), ("unique", None))
        self.assertRegex(" ".join(res.review), "no relocatable reference")

    def test_a_branch_follows_its_destination(self) -> None:
        old = body(1, 600)
        new = body(2, 10) + old[:250] + body(3, 4) + old[250:]      # four instructions more between entry and destination
        branch = rtf.pcrel_encode(0x14000000, OLD_VA + 400, OLD_VA + 4 * 400)
        res = rtf.relocate(self.images(old, new), self.fixup(old, 100, [branch]))
        w, = struct.unpack("<I", res.new.replacement)
        self.assertEqual(rtf.pcrel_dest(w, NEW_VA + 4 * 110), NEW_VA + 4 * 414)
        self.assertRegex(res.review[0], "branch destination moved by")

    def test_a_branch_to_changed_code_needs_a_person(self) -> None:
        old = body(1, 600)
        new = body(2, 10) + old[:410] + body(3, 4) + old[414:]
        branch = rtf.pcrel_encode(0x14000000, OLD_VA + 400, OLD_VA + 4 * 400)
        f = self.fixup(old, 100, [branch])
        rel = self.images(old, new)
        res = rtf.relocate(rel, f)
        self.assertEqual(res.review, ["instruction 0: at the branch destination 0x4640, 4 of 97 surrounding instructions differ"])
        res, = rtf.relocate_all([f], lambda n: rel.src.path, lambda n: rel.dst.path, {("f", TEXT + 1600): TEXT + 1640})
        self.assertTrue(res.clean, res.review)


class FileTests(Case):
    def test_fat_slice_of_the_same_cpu_is_used(self) -> None:
        old = body(1, 200)
        new = body(2, 8) + old
        (self.dir / "old").write_bytes(macho_file(old, OLD_VA, fat=True))
        (self.dir / "new").write_bytes(macho_file(new, NEW_VA, fat=True))
        f = self.fixup(old, 100, [NOP])
        f = rtf.Fixup("f", f.offset + 0x4000, f.original, f.replacement)
        res, = rtf.relocate_all([f], lambda n: self.dir / "old", lambda n: self.dir / "new")
        self.assertEqual((res.clean, res.new.offset), (True, f.offset + 32))

    def test_find_file(self) -> None:
        root = self.dir / "root"
        (root / "usr/libexec").mkdir(parents=True)
        (root / "usr/libexec/tool").write_bytes(b"x")
        self.assertEqual(rtf.find_file([root], "tool", {}), root / "usr/libexec/tool")
        for bad in ("../tool", "absent"):
            with self.subTest(bad), self.assertRaises(rtf.InputError):
                rtf.find_file([root], bad, {})

    def test_malformed_entries(self) -> None:
        for text in ("f,10,1f2003d5", "f,10,1f2003d5,1f20", "f,11,1f2003d5,1f2003d5", "f,zz,1f2003d5,1f2003d5",
                     "f,10," + "1f2003d5" * 5 + "," + "1f2003d5" * 5):
            with self.subTest(text), self.assertRaises(rtf.InputError):
                rtf.Fixup.parse(text)

    def test_command_line_end_to_end(self) -> None:
        old = body(1, 300)
        source, target = self.dir / "s", self.dir / "t"
        for root, words, va, build in ((source, old, OLD_VA, "10A1"), (target, body(2, 5) + old[:240] + body(3, 60), NEW_VA, "10A2")):
            (root / "usr/libexec").mkdir(parents=True)
            (root / "usr/libexec/tool").write_bytes(cache_file(words, va))
            (root / "System/Library/CoreServices").mkdir(parents=True)
            (root / "System/Library/CoreServices/SystemVersion.plist").write_text(
                f'<plist version="1.0"><dict><key>ProductBuildVersion</key><string>{build}</string></dict></plist>')
        entries = [rtf.Fixup("tool", TEXT + 4 * i, struct.pack("<I", old[i]), struct.pack("<I", NOP)).format() for i in (100, 270)]
        board = self.dir / "board.toml"
        board.write_text('[board]\nos_profile = "macos-1.0-10A1"\n[payload]\ntext_fixups = [\n'
                         + "".join(f'  "{e}",\n' for e in entries) + ']\n'
                         # Another build may hold the same line, for a file that did not change.
                         f'[os_overrides."macos-1.0-10A3".payload]\ntext_fixups = [\n  "{entries[0]}",\n]\n')
        profile = self.dir / "profile.toml"
        profile.write_text('"name" = "macos-1.0-10A1"\nos_volume_uuid = "AAAA"\n"darwin" = "25.5.0"\n')
        args = ["--board", str(board), "--source-root", str(source), "--target-root", str(target), "--places", str(self.dir / "none"),
                "--report", str(self.dir / "r.json"), "--draft-dir", str(self.dir / "d"), "--os-profile", str(profile)]
        before = board.read_bytes()
        self.assertEqual(rtf.main(args), 1)
        self.assertEqual(board.read_bytes(), before)
        text = (self.dir / "r.json").read_text()
        rep = json.loads(text)
        self.assertEqual((rep["source_build"], rep["target_build"]), ("10A1", "10A2"))
        self.assertEqual([e["state"] for e in rep["entries"]], ["unique", "missing"])
        for i in (100, 270):
            self.assertNotIn(struct.pack("<I", old[i]).hex(), text, "the report must not hold instructions")
        draft = (self.dir / "d/board.10A2.toml").read_text()
        self.assertEqual(tomllib.loads(draft)["payload"]["text_fixups"],
                         [f"tool,{TEXT + 420:x},{struct.pack('<I', old[100]).hex()},1f2003d5"])
        self.assertEqual(tomllib.loads(draft)["board"]["os_profile"], "macos-1.0-10A2")
        self.assertEqual(tomllib.loads(draft)["os_overrides"]["macos-1.0-10A3"]["payload"]["text_fixups"], entries[:1])
        self.assertIn("# TODO entry 1", draft)
        made = tomllib.loads((self.dir / "d/profile.10A2.toml").read_text())
        self.assertEqual(made, {"name": "macos-1.0-10A2", "os_volume_uuid": "TODO-10A2", "darwin": "25.5.0"})
        self.assertEqual(rtf.main([*args, "--place", f"tool+{TEXT + 1080:x}={TEXT + 1000:x}"]), 1, "the given place holds other code")
        self.assertEqual(rtf.main(["--board", str(board), "--source-root", str(target), "--target-root", str(target)]), 2)


class BoardTests(unittest.TestCase):
    def check_places(self, board: dict) -> int:
        """Every place for the build `board` describes belongs to one of its entries; returns how many there are."""
        fixups = [rtf.Fixup.parse(t) for t in board["payload"]["text_fixups"]]
        known = {(f.name, o) for f in fixups for o in f.confirmable()}
        source = board["board"]["os_profile"].rsplit("-", 1)[-1]
        count = 0
        for target in tomllib.loads(rtf.PLACES_TOML.read_text()).get(source, {}):
            places = rtf.load_places(rtf.PLACES_TOML, source, target, [])
            self.assertLessEqual(set(places), known, f"{source} to {target}: a place for an entry board.toml does not have")
            count += len(places)
        return count

    def test_board_entries_and_confirmed_places(self) -> None:
        board = tomllib.loads(rtf.BOARD_TOML.read_text())
        listed = board["payload"]["text_fixups"]
        self.assertEqual([rtf.Fixup.parse(t).format() for t in listed], listed)
        self.check_places(board)

    def test_every_place_is_an_instruction_offset(self) -> None:
        text = rtf.PLACES_TOML.read_text()
        for source, targets in tomllib.loads(text).items():
            for target in targets:
                places = rtf.load_places(rtf.PLACES_TOML, source, target, [])
                self.assertTrue(places)
                self.assertTrue(all(old % 4 == new % 4 == 0 for (_, old), new in places.items()))
        self.assertIsNone(re.search(r"[0-9a-f]{8}\"", text), "offsets only, no instructions")

    def test_places_of_another_source_build_do_not_apply(self) -> None:
        board = {"board": {"os_profile": "macos-1.0-10A2"}, "payload": {"text_fixups": ["tool,4190,1f2003d5,1f2003d5"]}}
        self.assertEqual(self.check_places(board), 0)


if __name__ == "__main__":
    unittest.main()
