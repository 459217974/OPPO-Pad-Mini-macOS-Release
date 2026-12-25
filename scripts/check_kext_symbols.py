#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""List the kernel symbols the prelinked Apple kexts of a macOS build need and our kernel does not define.

  python3 scripts/check_kext_symbols.py --kernel <mach.development...unstripped> \\
      --profile <UniXNU profile.toml> --current <kernelcache of the current build> --target <kernelcache of the new build>

The kernelcaches are symbol-bearing macOS filesets, decompressed or as the .im4p/restore file. Everything is read-only
and offline; the output holds symbol names only.

The kexts looked at are the profile's prelink roots and every kext they take a symbol from. A name counts as needed when
the build's own kernel defines it. Names the current build already needs and our kernel lacks are known gaps (XnuPrelink
deals with them); a name only the new build needs is a new gap, and the prelink of that build stops there.

Exit code: 0 without a new gap, 1 with one, 2 on unusable input.
"""
from __future__ import annotations

import argparse
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

LC_SYMTAB = 0x2
LC_FILESET_ENTRY = 0x80000035
MH_FILESET = 12
KERNEL = "com.apple.kernel"


class InputError(RuntimeError):
    pass


def load_commands(data: bytes, at: int):
    if data[at:at + 4] != b"\xcf\xfa\xed\xfe":
        raise InputError("not a 64-bit Mach-O")
    count, pos = struct.unpack_from("<I", data, at + 16)[0], at + 32
    for _ in range(count):
        cmd, size = struct.unpack_from("<II", data, pos)
        yield cmd, pos
        pos += size


def symbols(data: bytes, at: int = 0) -> tuple[set[str], set[str]]:
    """(defined, undefined) symbol names of the Mach-O whose header is at `at`."""
    defined, undefined = set(), set()
    for cmd, pos in load_commands(data, at):
        if cmd != LC_SYMTAB:
            continue
        symoff, count, stroff, _ = struct.unpack_from("<4I", data, pos + 8)
        for i in range(count):
            strx, kind = struct.unpack_from("<IB", data, symoff + 16 * i)
            if kind & 0xE0:                      # debugger entries
                continue
            start = stroff + strx
            name = data[start:data.index(b"\0", start)].decode()
            (defined if kind & 0x0E else undefined).add(name)
    return defined, undefined


def fileset(data: bytes) -> dict[str, tuple[set[str], set[str]]]:
    if data[:4] != b"\xcf\xfa\xed\xfe" or struct.unpack_from("<I", data, 12)[0] != MH_FILESET:
        raise InputError("not a kernel collection")
    out = {}
    for cmd, pos in load_commands(data, 0):
        if cmd == LC_FILESET_ENTRY:
            _va, fileoff, name = struct.unpack_from("<QQI", data, pos + 8)
            start = pos + name
            out[data[start:data.index(b"\0", start)].decode()] = symbols(data, fileoff)
    if len(out.get(KERNEL, ((), ()))[0]) < 4000:
        raise InputError("the kernel of this collection has no full symbol table")
    return out


def read_kernelcache(path: Path) -> bytes:
    """The decompressed collection; an lzfse-compressed one goes through macOS's compression_tool."""
    data = path.read_bytes()
    if data[:4] == b"\xcf\xfa\xed\xfe":
        return data
    start, end = data.find(b"bvx2"), data.rfind(b"bvx$")
    tool = shutil.which("compression_tool")
    if start < 0 or end < start or tool is None:
        raise InputError(f"{path}: neither a Mach-O nor an lzfse-compressed kernelcache (or compression_tool is missing)")
    with tempfile.TemporaryDirectory() as td:
        packed, plain = Path(td) / "kc.lzfse", Path(td) / "kc"
        packed.write_bytes(data[start:end + 4])
        subprocess.run([tool, "-decode", "-a", "lzfse", "-i", str(packed), "-o", str(plain)], check=True,
                       stdin=subprocess.DEVNULL, capture_output=True)
        return plain.read_bytes()


def closure(kexts: dict[str, tuple[set[str], set[str]]], roots: list[str]) -> tuple[set[str], list[str]]:
    """The roots of the profile and the kexts they import from; and the roots this collection lacks."""
    skip = {r[1:] for r in roots if r.startswith("!")}
    wanted = [r for r in roots if not r.startswith("!")]
    kernel = kexts[KERNEL][0]
    owner: dict[str, str] = {}
    for name, (defined, _) in kexts.items():
        if name != KERNEL and name not in skip:
            for s in defined:
                owner.setdefault(s, name)
    seen, todo = set(), [r for r in wanted if r in kexts]
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        todo += {owner[s] for s in kexts[name][1] if s not in kernel and s in owner} - seen
    return seen, [r for r in wanted if r not in kexts]


def gaps(kexts: dict[str, tuple[set[str], set[str]]], roots: list[str], ours: set[str]) -> tuple[dict[str, list[str]], list[str]]:
    """Needed kernel symbols we do not define -> the kexts that need them."""
    kernel, (chosen, absent) = kexts[KERNEL][0], closure(kexts, roots)
    out: dict[str, list[str]] = {}
    for name in sorted(chosen):
        for s in kexts[name][1] & kernel - ours:
            out.setdefault(s, []).append(name)
    return out, absent


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--kernel", type=Path, required=True, help="our kernel with symbols")
    ap.add_argument("--profile", type=Path, required=True, help="UniXNU profile.toml with [kernel.prelink] roots")
    ap.add_argument("--current", type=Path, required=True, help="kernelcache of the current build")
    ap.add_argument("--target", type=Path, required=True, help="kernelcache of the new build")
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)
    try:
        ours = symbols(args.kernel.read_bytes())[0]
        roots = tomllib.loads(args.profile.read_text())["kernel"]["prelink"]["roots"]
        old, absent_now = gaps(fileset(read_kernelcache(args.current)), roots, ours)
        new, absent = gaps(fileset(read_kernelcache(args.target)), roots, ours)
        absent = [r for r in absent if r not in absent_now]      # a codeless kext is an entry of neither
    except (InputError, OSError, KeyError, subprocess.CalledProcessError, tomllib.TOMLDecodeError) as e:
        print(f"check_kext_symbols: {e}", file=sys.stderr)
        return 2
    added = {s: new[s] for s in sorted(set(new) - set(old))}
    known = {s: new[s] for s in sorted(set(new) & set(old))}
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps({"new_gaps": added, "known_gaps": known, "roots_gone": absent}, indent=2) + "\n")
    for s, users in added.items():
        print(f"NEW   {s}  <- {', '.join(users)}")
    for s, users in known.items():
        print(f"known {s}  <- {', '.join(users)}")
    for r in absent:
        print(f"root gone from the target collection: {r}")
    print(f"{len(added)} new gap(s), {len(known)} known gap(s), {len(absent)} root(s) gone from the target collection")
    return 1 if added else 0


if __name__ == "__main__":
    raise SystemExit(main())
