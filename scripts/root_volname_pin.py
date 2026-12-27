#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pins of the SystemOS volume superblock, for the name "Macintosh HD" (board/opd2515/package/Opd2515RootVolname.h).

For a SHNGROOT v2 image (or the raw SystemOS window with --raw) it finds the APFS volume superblock that the kernel mounts:
container superblock -> newest valid checkpoint superblock -> container object map -> newest mapping of the volume's object
id. It prints the 4 KiB block number and the SHA-256 of that block, checks them against the header (--check-header) or
writes them into it (--write-header). The build is the one whose pinned SystemOS image SHA-256 in scripts/build_shngroot.py
(PINNED_WINDOWS, TARGET_PROFILE) the window has; only pinned builds get a pin.

Reads the image only. Zero third-party dependencies.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import re
import struct
import sys
import uuid
from pathlib import Path
from typing import BinaryIO, Callable

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "board/opd2515/package/Opd2515RootVolname.h"
BLOCK = 4096
NAME_OFFSET = 0x2C0
NAME_BYTES = 256
WINDOW = "SystemOS"


class PinError(RuntimeError):
    pass


def fletcher64(block: bytes) -> int:
    """APFS object checksum of `block`, as stored in its bytes 0..7."""
    mod = 0xFFFFFFFF
    s1 = s2 = 0
    for (word,) in struct.iter_unpack("<I", block[8:]):
        s1 = (s1 + word) % mod
        s2 = (s2 + s1) % mod
    low = mod - (s1 + s2) % mod
    high = mod - (s1 + low) % mod
    return high << 32 | low


def checksum_ok(block: bytes) -> bool:
    return struct.unpack_from("<Q", block, 0)[0] == fletcher64(block)


def renamed(block: bytes, name: str = "Macintosh HD") -> bytes:
    """`block` (a volume superblock) with another apfs_volname and the checksum for it."""
    raw = name.encode("utf-8")
    if len(raw) >= NAME_BYTES:
        raise PinError(f"name too long: {name!r}")
    out = bytearray(block)
    out[NAME_OFFSET : NAME_OFFSET + NAME_BYTES] = raw + bytes(NAME_BYTES - len(raw))
    struct.pack_into("<Q", out, 0, fletcher64(bytes(out)))
    return bytes(out)


def _omap_leaves(read: Callable[[int], bytes], node_block: int, out: list, depth: int = 0) -> None:
    if depth > 8:
        raise PinError("object map tree too deep")
    node = read(node_block)
    if not checksum_ok(node):
        raise PinError(f"object map node {node_block}: bad checksum")
    flags, level, nkeys = struct.unpack_from("<HHI", node, 0x20)
    toc_off, toc_len = struct.unpack_from("<HH", node, 0x28)
    if not flags & 4:
        raise PinError(f"object map node {node_block}: entries are not of fixed size")
    keys = 0x38 + toc_off + toc_len
    values_end = BLOCK - (40 if flags & 1 else 0)  # a root node ends with btree_info_t
    for i in range(nkeys):
        k, v = struct.unpack_from("<HH", node, 0x38 + toc_off + 4 * i)
        oid, xid = struct.unpack_from("<QQ", node, keys + k)
        if level == 0:
            vflags, _size, paddr = struct.unpack_from("<IIQ", node, values_end - v)
            out.append((oid, xid, vflags, paddr))
        else:
            (child,) = struct.unpack_from("<Q", node, values_end - v)
            _omap_leaves(read, child, out, depth + 1)


def find_volume_superblock(read: Callable[[int], bytes], volume_uuid: str) -> dict:
    """The volume superblock of `volume_uuid` that the newest checkpoint maps. `read(n)` returns 4 KiB block n."""
    first = read(0)
    if first[0x20:0x24] != b"NXSB":
        raise PinError("block 0 is no APFS container superblock")
    if struct.unpack_from("<I", first, 0x24)[0] != BLOCK:
        raise PinError("APFS block size is not 4096")
    desc_blocks, = struct.unpack_from("<I", first, 0x68)
    desc_base, = struct.unpack_from("<Q", first, 0x70)
    if desc_blocks & 0x80000000:
        raise PinError("checkpoint descriptor area is a tree")
    newest = None
    for i in range(desc_blocks):
        blk = read(desc_base + i)
        if blk[0x20:0x24] == b"NXSB" and checksum_ok(blk):
            xid = struct.unpack_from("<Q", blk, 0x10)[0]
            if newest is None or xid > newest[0]:
                newest = (xid, blk)
    if newest is None:
        raise PinError("no valid checkpoint superblock")
    xid, nx = newest
    omap_block, = struct.unpack_from("<Q", nx, 0xA0)
    max_fs, = struct.unpack_from("<I", nx, 0xB4)
    fs_oids = [o for o in struct.unpack_from(f"<{max_fs}Q", nx, 0xB8) if o]
    omap = read(omap_block)
    if not checksum_ok(omap):
        raise PinError("container object map: bad checksum")
    leaves: list = []
    _omap_leaves(read, struct.unpack_from("<Q", omap, 0x30)[0], leaves)
    want = volume_uuid.upper()
    for fs_oid in fs_oids:
        mapped = [e for e in leaves if e[0] == fs_oid and e[1] <= xid]
        if not mapped:
            continue
        _oid, map_xid, vflags, paddr = max(mapped, key=lambda e: e[1])
        blk = read(paddr)
        if blk[0x20:0x24] != b"APSB" or not checksum_ok(blk):
            raise PinError(f"volume object {fs_oid}: block {paddr} is no valid volume superblock")
        if str(uuid.UUID(bytes=blk[0xF0:0x100])).upper() != want:
            continue
        if vflags:
            raise PinError(f"volume {want}: object map entry flags 0x{vflags:x} (encrypted or deleted)")
        return {
            "block": paddr,
            "sha256": hashlib.sha256(blk).hexdigest(),
            "name": blk[NAME_OFFSET : NAME_OFFSET + NAME_BYTES].split(b"\0", 1)[0].decode("utf-8"),
            "checkpoint_xid": xid,
            "volume_xid": map_xid,
        }
    raise PinError(f"volume {want} is not in the newest checkpoint")


def _load_build_shngroot():
    spec = importlib.util.spec_from_file_location("build_shngroot_pins", ROOT / "scripts/build_shngroot.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def systemos_pins() -> dict[str, dict]:
    """build -> pinned SystemOS window of scripts/build_shngroot.py."""
    mod = _load_build_shngroot()
    return {mod.TARGET_PROFILE["build"]: next(w for w in mod.PINNED_WINDOWS if w["name"] == WINDOW)}


def _window_reader(f: BinaryIO, offset: int, size: int) -> Callable[[int], bytes]:
    def read(n: int) -> bytes:
        if n < 0 or (n + 1) * BLOCK > size:
            raise PinError(f"block {n} is outside the window")
        f.seek(offset + n * BLOCK)
        blk = f.read(BLOCK)
        if len(blk) != BLOCK:
            raise PinError(f"block {n}: short read")
        return blk
    return read


def _sha256_range(f: BinaryIO, offset: int, size: int) -> str:
    h = hashlib.sha256()
    f.seek(offset)
    left = size
    while left:
        chunk = f.read(min(8 << 20, left))
        if not chunk:
            raise PinError("image is shorter than its window")
        h.update(chunk)
        left -= len(chunk)
    return h.hexdigest()


def systemos_window(f: BinaryIO, raw: bool) -> tuple[int, int, str]:
    """(offset, size, image SHA-256) of the SystemOS window in a SHNGROOT v2 image, or of a raw window."""
    if raw:
        f.seek(0, 2)
        size = f.tell()
        return 0, size, _sha256_range(f, 0, size)
    f.seek(0)
    hdr = f.read(BLOCK)
    if hdr[:8] != b"SHNGROOT":
        raise PinError("no SHNGROOT header (a raw SystemOS window needs --raw)")
    _ver, count, _total = struct.unpack_from("<IIQ", hdr, 8)
    for i in range(min(count, 31)):
        name, off, size, _blk, flags, sha, _ = struct.unpack_from("<32sQQII32s40s", hdr, 24 + 128 * i)
        if name.split(b"\0", 1)[0] == WINDOW.encode() and flags == 1:
            actual = _sha256_range(f, off, size)
            if actual != sha.hex():
                raise PinError(f"SystemOS window SHA-256 {actual} is not the header's {sha.hex()}")
            return off, size, actual
    raise PinError("no SystemOS window in the SHNGROOT header")


def pin_of_image(path: Path, raw: bool = False) -> dict:
    with path.open("rb") as f:
        offset, size, image_sha = systemos_window(f, raw)
        builds = [b for b, w in systemos_pins().items() if w["image_sha256"] == image_sha and w["image_bytes"] == size]
        if not builds:
            raise PinError(f"SystemOS window {image_sha} is not pinned in scripts/build_shngroot.py")
        build = builds[0]
        sb = find_volume_superblock(_window_reader(f, offset, size), systemos_pins()[build]["volume_uuid"])
    return {"build": build, "image_sha256": image_sha, **sb}


def _bytes_init(hex_digest: str, indent: str) -> str:
    raw = bytes.fromhex(hex_digest)
    rows = [", ".join(f"0x{b:02x}" for b in raw[i : i + 16]) for i in (0, 16)]
    return "{" + rows[0] + ",\n" + indent + " " + rows[1] + "}"


def render_pins(pins: list[dict]) -> str:
    """The text between the BEGIN PINS and END PINS lines of the header."""
    rows = []
    for p in sorted(pins, key=lambda p: p["build"]):
        rows.append(
            f'    {{"{p["build"]}",\n'
            f"     {_bytes_init(p['image_sha256'], '     ')},\n"
            f"     {p['block']},\n"
            f"     {_bytes_init(p['sha256'], '     ')}}},\n"
        )
    return "constexpr Pin kPins[] = {\n" + "".join(rows) + "};\n"


PIN_BLOCK = re.compile(r"(// BEGIN PINS[^\n]*\n)(.*?)(// END PINS\n)", re.S)
PIN_ROW = re.compile(r'\{"(\w+)",\s*\{([^}]*)\},\s*(\d+),\s*\{([^}]*)\}\}', re.S)


def header_pins(text: str) -> list[dict]:
    m = PIN_BLOCK.search(text)
    if not m:
        raise PinError("header has no BEGIN PINS / END PINS block")

    def digest(body: str) -> str:
        vals = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", body)]
        if len(vals) != 32:
            raise PinError("a digest in the header does not have 32 bytes")
        return bytes(vals).hex()

    return [{"build": b, "image_sha256": digest(i), "block": int(n), "sha256": digest(s)}
            for b, i, n, s in PIN_ROW.findall(m.group(2))]


def with_pin(text: str, pin: dict) -> str:
    pins = [p for p in header_pins(text) if p["build"] != pin["build"]]
    pins.append({k: pin[k] for k in ("build", "image_sha256", "block", "sha256")})
    m = PIN_BLOCK.search(text)
    return text[: m.start(2)] + render_pins(pins) + text[m.end(2) :]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("image", type=Path, help="SHNGROOT v2 image, or with --raw the decrypted SystemOS disk image")
    ap.add_argument("--raw", action="store_true", help="the image is the SystemOS window itself")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--check-header", action="store_true", help="fail unless the header has this pin")
    mode.add_argument("--write-header", action="store_true", help="put this pin into the header")
    ap.add_argument("--header", type=Path, default=HEADER)
    args = ap.parse_args(argv)
    try:
        pin = pin_of_image(args.image, args.raw)
        print(f"build={pin['build']} block={pin['block']} sha256={pin['sha256']} name={pin['name']} "
              f"checkpoint_xid={pin['checkpoint_xid']} volume_xid={pin['volume_xid']} image_sha256={pin['image_sha256']}")
        text = args.header.read_text(encoding="utf-8")
        if args.write_header:
            args.header.write_text(with_pin(text, pin), encoding="utf-8")
            print(f"wrote {args.header}")
        elif args.check_header:
            have = {p["build"]: p for p in header_pins(text)}.get(pin["build"])
            want = {k: pin[k] for k in ("build", "image_sha256", "block", "sha256")}
            if have != want:
                print(f"header pin {have} is not {want}", file=sys.stderr)
                return 1
            print("header pin matches")
        return 0
    except (PinError, OSError) as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
