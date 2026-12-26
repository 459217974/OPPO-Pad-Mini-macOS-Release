#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Write the driver interface descriptions of another macOS build from those of the current one, offline.

  python3 scripts/generate_driver_abi.py --source-build <current build> --source <its kernelcache> \\
      --target-build <new build> --target <its kernelcache.release.mac17j> --out-dir board/opd2515/scripts \\
      [--unixnu work/UniXNU --unixnu-out <directory>]

board/opd2515/scripts/<class>-<build>.json holds addresses, vtable slots and structure offsets of the Apple classes our
drivers derive from. Both kernelcaches keep their symbols, so every address is found again by the name it has in its kext.
Structure offsets carry over only because the code that uses them is the same; this is checked, not assumed:

  - each class keeps its number of vtable slots and every slot its pointer-authentication diversity;
  - every function of the class is the same instruction by instruction. Only distances and the low address bits formed from
    a page address may differ, since they follow the layout of the collection;
  - the source description agrees with the source kernelcache.

A failed check stops the tool, and the description has to be read from the disassembly instead. Functions of the same kext
outside the class that differ are listed for review.

With --unixnu the two tables of the UniXNU checkout that hold addresses of the build are written below --unixnu-out, and the
values its OS profile needs are printed. The inputs are only read; the output holds addresses and names, no Apple code.

Exit code: 0 when everything was written, 1 when a check failed, 2 on unusable input.
"""
from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_kext_symbols as kext

ROOT = Path(__file__).resolve().parents[1]
KERNEL = kext.KERNEL
AMFI = "com.apple.driver.AppleMobileFileIntegrity"
FAIRPLAY = "com.apple.driver.FairPlayIOKit"
NAMES = ("hid-device", "hid-event-service", "legacy-display", "net-ether", "software-aes", "usb-xhci")
BACKLIGHT = ("__ZN17AppleARMBacklight10gMetaClassE", "__ZN17AppleARMBacklight9metaClassE",
             "__ZN17AppleARMBacklightC2EPK11OSMetaClass", "__ZN17AppleARMBacklightD2Ev")
LC_SEGMENT_64 = 0x19


class CheckError(RuntimeError):
    pass


class Collection:
    """Segments, sections and symbols of a kernel collection, by kext."""

    def __init__(self, data: bytes):
        self.data = data
        self.sha256 = hashlib.sha256(data).hexdigest()
        if data[:4] != b"\xcf\xfa\xed\xfe" or struct.unpack_from("<I", data, 12)[0] != kext.MH_FILESET:
            raise kext.InputError("not a kernel collection")
        self.maps, entries = [], {}
        for cmd, pos in kext.load_commands(data, 0):
            if cmd == LC_SEGMENT_64:
                va, _, off, size = struct.unpack_from("<4Q", data, pos + 24)
                self.maps.append((va, off, size))
            elif cmd == kext.LC_FILESET_ENTRY:
                _, off, name = struct.unpack_from("<QQI", data, pos + 8)
                entries[self.string(pos + name)] = off
        self.base = min(va for va, _, size in self.maps if size)
        self.symbols, self.sections, self.segments, self.names = {}, {}, {}, {}
        for kext_id, off in entries.items():
            self._entry(kext_id, off)

    def string(self, at: int) -> str:
        return self.data[at:self.data.index(b"\0", at)].decode()

    def _entry(self, kext_id: str, off: int) -> None:
        data = self.data
        syms, secs, segs = {}, [], []
        for cmd, pos in kext.load_commands(data, off):
            if cmd == LC_SEGMENT_64:
                va, size = struct.unpack_from("<2Q", data, pos + 24)
                segs.append((data[pos + 8:pos + 24].rstrip(b"\0").decode(), va, size))
                for i in range(struct.unpack_from("<I", data, pos + 64)[0]):
                    at = pos + 72 + 80 * i
                    secs.append((data[at:at + 16].rstrip(b"\0").decode(), *struct.unpack_from("<2Q", data, at + 32)))
            elif cmd == kext.LC_SYMTAB:
                symoff, count, stroff, _ = struct.unpack_from("<4I", data, pos + 8)
                for i in range(count):
                    strx, kind, _, _, va = struct.unpack_from("<IBBHQ", data, symoff + 16 * i)
                    if kind & 0xE0 or not kind & 0x0E:
                        continue
                    name = self.string(stroff + strx)
                    syms.setdefault(name, []).append(va)
                    self.names.setdefault(va, []).append((kext_id, name))
        self.symbols[kext_id], self.sections[kext_id], self.segments[kext_id] = syms, secs, segs

    def read(self, va: int, size: int) -> bytes:
        for start, off, length in self.maps:
            if start <= va and va + size <= start + length:
                return self.data[off + va - start:off + va - start + size]
        raise CheckError(f"{va:#x} is not in the collection")

    def pointer(self, va: int) -> tuple[int, int, int]:
        """(destination, diversity, raw value) of a chained kernel-collection pointer."""
        raw = struct.unpack("<Q", self.read(va, 8))[0]
        return self.base + (raw & 0x3FFFFFFF), raw >> 32 & 0xFFFF, raw

    def one(self, kext_id: str, name: str) -> int:
        found = self.symbols.get(kext_id, {}).get(name, [])
        if len(found) != 1:
            raise CheckError(f"{kext_id}: {len(found)} symbols named {name}")
        return found[0]

    def functions(self, kext_id: str) -> dict[str, tuple[int, ...]]:
        """Name -> instructions, for the names that occur once."""
        text = next((s for s in self.sections[kext_id] if s[0] == "__text"), None)
        if text is None:
            return {}
        _, start, size = text
        code = struct.unpack(f"<{size // 4}I", self.read(start, size & ~3))
        inside = {n: v[0] for n, v in self.symbols[kext_id].items() if len(v) == 1 and start <= v[0] < start + size}
        edges = sorted({va for v in self.symbols[kext_id].values() for va in v if start <= va < start + size}) + [start + size]
        return {n: code[(va - start) // 4:(edges[bisect.bisect_right(edges, va)] - start) // 4] for n, va in inside.items()}


def normalized(words) -> list[int]:
    """Instructions without distances and without the low bits of addresses formed from an adrp."""
    out, pages = [], set()
    for w in words:
        rd, rn, key = w & 31, w >> 5 & 31, w
        if w & 0x9F000000 == 0x90000000:                                    # adrp
            key = w & 0x9F00001F
            pages.add(rd)
        elif w & 0x9F000000 == 0x10000000:                                  # adr
            key = w & 0x9F00001F
            pages.discard(rd)
        elif w & 0x7C000000 == 0x14000000:                                  # b, bl
            key = w & 0xFC000000
            if w >> 31:
                pages -= set(range(19))
        elif w & 0xFF000000 == 0x91000000:                                  # add with an immediate
            if rn in pages:
                key = w & ~(0xFFF << 10)
            pages.discard(rd)
        elif w & 0x3B000000 == 0x39000000:                                  # load, store with an unsigned offset
            if rn in pages:
                key = w & ~(0xFFF << 10)
            if w >> 22 & 3 and not w >> 26 & 1:
                pages.discard(rd)
        elif w & 0x3A000000 != 0x28000000 and w & 0xFE000000 not in (0x54000000, 0xD6000000, 0x34000000, 0xB4000000):
            pages.discard(rd)
        out.append(key)
    return out


def translate(src: Collection, dst: Collection, va: int) -> int:
    """The address in dst of what has a symbol at va in src. Of several symbols with one name the one in the same place in
    address order counts, when both builds have the same number of them."""
    found = set()
    for kext_id, name in src.names.get(va, []):
        old, new = (sorted(set(c.symbols.get(kext_id, {}).get(name, []))) for c in (src, dst))
        if len(old) == len(new):
            found.add(new[old.index(va)])
    if len(found) != 1:
        raise CheckError(f"{va:#x} {src.names.get(va, 'has no symbol')} is found at {len(found)} addresses of the target")
    return found.pop()


def move_inside(src: Collection, dst: Collection, kext_id: str, va: int) -> int:
    """The counterpart of an address within a symbol: a field of kernel data, or an instruction of an unchanged function."""
    for distance in range(8):
        if va - distance in src.names:
            return translate(src, dst, va - distance) + distance
    old, new = src.functions(kext_id), dst.functions(kext_id)
    for name, code in old.items():
        start = src.one(kext_id, name)
        if start <= va < start + 4 * len(code):
            if name not in new or normalized(code) != normalized(new[name]):
                raise CheckError(f"{kext_id}: {name}, which holds {va:#x}, differs in the target")
            return dst.one(kext_id, name) + va - start
    raise CheckError(f"{va:#x} has no counterpart")


def class_of(src: Collection, vtable: int) -> tuple[str, str]:
    """(kext, symbol) of the vtable whose first slot is at `vtable`."""
    found = [(k, n) for k, n in src.names.get(vtable - 16, []) if n.startswith("__ZTV")]
    if len(found) != 1:
        raise CheckError(f"no vtable symbol at {vtable - 16:#x}")
    return found[0]


def move_vtable(src: Collection, dst: Collection, vtable: str, slots: list, pure: str) -> tuple[str, list]:
    """The vtable of the same class in dst. A slot given as pure keeps the diversity of the description."""
    kext_id, symbol = class_of(src, int(vtable, 16))
    old, new = int(vtable, 16), dst.one(kext_id, symbol) + 16
    if src.pointer(old + 8 * len(slots))[2] or dst.pointer(new + 8 * len(slots))[2]:
        raise CheckError(f"{symbol}: the vtable does not end after {len(slots)} slots")
    moved = []
    for i, (target, diversity) in enumerate(slots):
        was, now = src.pointer(old + 8 * i), dst.pointer(new + 8 * i)
        if was[0] != int(target, 16) or was[1] != int(diversity, 16) and target != pure:
            raise CheckError(f"{symbol} slot {i}: the description does not match the source kernelcache")
        if now[1] != was[1] or now[0] != translate(src, dst, was[0]):
            raise CheckError(f"{symbol} slot {i}: another method or signature in the target")
        moved.append([hex(now[0]), diversity])
    return hex(new), moved


def compare_class(src: Collection, dst: Collection, kext_id: str, cls: str) -> list[str]:
    """Stop when a function of the class differs; the other functions of the kext that differ are returned."""
    old, new = src.functions(kext_id), dst.functions(kext_id)
    differ = sorted(n for n in old.keys() | new.keys()
                    if n not in old or n not in new or normalized(old[n]) != normalized(new[n]))
    own = [n for n in differ if re.match(rf"__ZN[A-Za-z]*{cls}", n)]
    if own:
        raise CheckError(f"{cls}: {len(own)} functions differ, its offsets have to be read again: {', '.join(own[:8])}")
    return differ


def move_segment(src: Collection, dst: Collection, span: list[str]) -> list[str]:
    start, end = (int(v, 16) for v in span)
    for kext_id, segs in src.segments.items():
        for i, (name, va, size) in enumerate(segs):
            if (va, va + size) == (start, end):
                now = dst.segments[kext_id][i]
                if now[0] != name:
                    raise CheckError(f"{kext_id}: segment {name} has another position")
                return [hex(now[1]), hex(now[1] + now[2])]
    raise CheckError(f"{start:#x}..{end:#x} is not a segment")


def move_description(src: Collection, dst: Collection, abi: dict) -> tuple[dict, list[str]]:
    if abi["kernelcache_sha256"] != src.sha256:
        raise CheckError("the description belongs to another kernelcache than --source")
    out, notes = dict(abi), []
    out["kernelcache_sha256"] = dst.sha256
    if src.base != dst.base:
        raise CheckError("the collections start at different addresses")
    for vtable, slots in (("vtable", "slots"), ("interface_vtable", "interface_slots")):
        if vtable in abi:
            kext_id, symbol = class_of(src, int(abi[vtable], 16))
            notes += [f"{kext_id}: {n}" for n in compare_class(src, dst, kext_id, symbol[len("__ZTV"):])]
            out[vtable], out[slots] = move_vtable(src, dst, abi[vtable], abi[slots], abi["pure_target"])
    out["pure_target"] = hex(translate(src, dst, int(abi["pure_target"], 16)))
    out["bindings"] = {n: hex(translate(src, dst, int(va, 16))) for n, va in abi["bindings"].items()}
    for key in ("family_text", "kernel_text"):
        if key in abi:
            out[key] = move_segment(src, dst, abi[key])
    if "checks" in abi:
        out["checks"] = []
        for va, code in abi["checks"]:
            now = translate(src, dst, int(va, 16))
            if dst.read(now, len(code) // 2).hex() != code:
                raise CheckError(f"the function at {va} has other instructions in the target")
            out["checks"].append([hex(now), code])
    return out, sorted(set(notes))


def move_accelerator(src: Collection, dst: Collection, abi: dict) -> dict:
    """UniXNU scripts/data/ioaccelerator-base-abi-<build>.json."""
    if abi["kernelcache_sha256"] != src.sha256:
        raise CheckError("the accelerator table belongs to another kernelcache than --source")
    kext_id, symbol = "com.apple.iokit.IOGraphicsFamily", f"__ZTV{len(abi['base_class'])}{abi['base_class']}"
    compare_class(src, dst, kext_id, symbol[len("__ZTV"):])
    old, new, count = src.one(kext_id, symbol) + 16, dst.one(kext_id, symbol) + 16, abi["virtual_entries"]
    for i in range(count):
        was, now = src.pointer(old + 8 * i), dst.pointer(new + 8 * i)
        if now[1] != was[1] or now[0] != translate(src, dst, was[0]):
            raise CheckError(f"{symbol} slot {i}: another method or signature in the target")
    if src.pointer(old + 8 * count)[2] or dst.pointer(new + 8 * count)[2]:
        raise CheckError(f"{symbol}: the vtable does not end after {count} slots")
    out = dict(abi, kernelcache_sha256=dst.sha256)
    for key in ("metaclass", "nondeleting_destructor"):
        out[key] = hex(translate(src, dst, int(abi[key], 16)))
    key = "protected_compatible_constructor_aliases"
    out[key] = [hex(translate(src, dst, int(v, 16))) for v in abi[key]]
    out["evidence"] = (abi["evidence"].replace(src.sha256[:16], dst.sha256[:16])
                       .replace(hex(old), hex(new)).replace(hex(old - 16), hex(new - 16)))
    return out


def move_sites(src: Collection, dst: Collection, table: dict, build: str, target: str) -> dict:
    """UniXNU kits/XnuPrelink/fixtures/fileset-<build>-symbols.json: pointer slots that need a special binding.

    A slot has no name, so it is found by its place in its section and must point to the same symbol plus the same addend.
    """
    if table["inputs"]["kernelcache_sha256"] != src.sha256:
        raise CheckError("the pointer table belongs to another kernelcache than --source")
    out = {"inputs": dict(table["inputs"], kernelcache_sha256=dst.sha256), "sites": []}
    for entry in table["sites"]:
        site, addend = int(entry["site"], 16), entry.get("addend", 0)
        kext_id, index = next((k, i) for k, secs in src.sections.items() if k in (AMFI, FAIRPLAY)
                              for i, (_, va, size) in enumerate(secs) if va <= site < va + size)
        name, va, size = src.sections[kext_id][index]
        new_name, new_va, new_size = dst.sections[kext_id][index]
        if (name, size) != (new_name, new_size):
            raise CheckError(f"{kext_id}: section {name} differs in the target")
        moved = new_va + site - va
        was, now = src.pointer(site), dst.pointer(moved)
        if now[0] - addend != translate(src, dst, was[0] - addend) or now[1:2] != was[1:2]:
            raise CheckError(f"{kext_id}: the pointer at {site:#x} has another destination in the target")
        # The evidence names the addresses it was read at; each is replaced by its counterpart.
        text = entry["evidence"].replace(build, target)
        for found in dict.fromkeys(re.findall(r"0xfffffe[0-9a-f]{10}", text)):
            old = int(found, 16)
            if va <= old < va + size:
                new = new_va + old - va
            else:
                new = move_inside(src, dst, kext_id, old)
            text = text.replace(found, f"@{new:x}@")
        out["sites"].append(dict(entry, site=hex(moved), evidence=re.sub(r"@([0-9a-f]+)@", r"0x\1", text)))
    return out


def dump(path: Path, value: dict, indent: int, end: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=indent, ensure_ascii=False) + end)
    print(f"wrote {path}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--source-build", required=True)
    ap.add_argument("--source", type=Path, required=True, help="kernelcache the current descriptions were read from")
    ap.add_argument("--target-build", required=True)
    ap.add_argument("--target", type=Path, required=True, help="kernelcache of the new build")
    ap.add_argument("--abi-dir", type=Path, default=ROOT / "board/opd2515/scripts", help="where the current descriptions are")
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--unixnu", type=Path, help="UniXNU checkout with the tables of the current build")
    ap.add_argument("--unixnu-out", type=Path, help="write the UniXNU tables below this directory")
    args = ap.parse_args(argv)
    try:
        src, dst = (Collection(kext.read_kernelcache(p)) for p in (args.source, args.target))
        written, notes = [], set()
        for name in NAMES:
            path = args.abi_dir / f"{name}-{args.source_build}.json"
            text = path.read_text()
            abi, differ = move_description(src, dst, json.loads(text))
            notes.update(differ)
            if "build" in abi:
                abi["build"] = args.target_build
            written.append((args.out_dir / f"{name}-{args.target_build}.json", abi, 1, "\n" if text.endswith("\n") else ""))
        kext_id = "com.apple.driver.AppleARMPlatform"
        compare_class(src, dst, kext_id, "17AppleARMBacklight")
        backlight = {n: dst.one(kext_id, n) for n in BACKLIGHT}
        if args.unixnu:
            for rel, move, indent in (("scripts/data/ioaccelerator-base-abi-{}.json", move_accelerator, 2),
                                      ("kits/XnuPrelink/fixtures/fileset-{}-symbols.json", None, 1)):
                text = (args.unixnu / rel.format(args.source_build)).read_text()
                table = json.loads(text)
                table = move(src, dst, table) if move else move_sites(src, dst, table, args.source_build, args.target_build)
                if args.unixnu_out:
                    written.append((args.unixnu_out / rel.format(args.target_build), table, indent,
                                    text[len(text.rstrip("\n")):]))
        amfi = dst.one(AMFI, "_amfi_register_mac_policy")
    except CheckError as e:
        print(f"generate_driver_abi: {e}", file=sys.stderr)
        return 1
    except (kext.InputError, OSError, KeyError, StopIteration, json.JSONDecodeError) as e:
        print(f"generate_driver_abi: {type(e).__name__}: {e}", file=sys.stderr)
        return 2
    for item in written:
        dump(*item)
    print(f"kernelcache_sha256 {dst.sha256}")
    print(f"early_security_init {AMFI}={amfi:#x}")
    for name, va in backlight.items():
        print(f"backlight {name} {va:#x}")
    for note in sorted(notes):
        print(f"review: outside the classes, differs: {note}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
