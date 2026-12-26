#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Write the interface description of an Apple class that a driver derives from, read from a symbol-bearing kernelcache.

  python3 scripts/read_class_abi.py --kernelcache <kernelcache> --kext com.apple.iokit.IOHIDFamily \\
      --class IOHIDEventService --bind __ZN10IOHIDEvent23ambientLightSensorEventEyjjjjjj \\
      --out board/opd2515/scripts/hid-event-service-<build>.json

The description has the layout of board/opd2515/scripts/hid-device-<build>.json: the vtable address, every slot as
(destination, pointer-authentication diversity), the instance size the class's OSMetaClass registers, the address of
__cxa_pure_virtual, and the addresses of the constructor, destructor, metaclass, vtable and of the extra names given with
--bind. slot_names holds the name of each slot's destination, so the driver build can check every slot of a subclass by
name. scripts/generate_driver_abi.py carries the description over to another build. The kernelcache is only read; the
output holds addresses and names, no Apple code.

Exit code: 0 when the description was written, 1 when the kernelcache does not have what is asked for, 2 on unusable input.
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_kext_symbols as kext
import generate_driver_abi as abi

BASE_SLOTS = 272          # IOService's vtable slots in 26C5035r and 26C91
COLLECTION_SLIDE = "0x1f000000000"


def instance_size(c: abi.Collection, kext_id: str, cls: str) -> int:
    """The size the class's MetaClass constructor passes to OSMetaClass::OSMetaClass (w3)."""
    found = set()
    for suffix in ("C1Ev", "C2Ev"):
        va = c.one(kext_id, f"__ZN{len(cls)}{cls}9MetaClass{suffix}")
        for i in range(32):
            word = struct.unpack("<I", c.read(va + 4 * i, 4))[0]
            if word & 0xFFE0001F == 0x52800003:          # movz w3, #imm16
                found.add(word >> 5 & 0xFFFF)
            if word == 0xD65F03C0:                       # ret
                break
    if len(found) != 1:
        raise abi.CheckError(f"{cls}: instance size not found ({sorted(found)})")
    return found.pop()


def describe(c: abi.Collection, kext_id: str, cls: str, extra: list[str]) -> dict:
    tag = f"{len(cls)}{cls}"
    vtable = c.one(kext_id, f"__ZTV{tag}") + 16
    slots, names = [], []
    while True:
        target, diversity, raw = c.pointer(vtable + 8 * len(slots))
        if not raw:
            break
        named = [n for _, n in c.names.get(target, [])]
        if not named:
            raise abi.CheckError(f"{cls} slot {len(slots)}: {target:#x} has no symbol")
        slots.append([hex(target), hex(diversity)])
        names.append(named[0])
    if len(slots) <= BASE_SLOTS:
        raise abi.CheckError(f"{cls}: {len(slots)} vtable slots, not more than IOService's {BASE_SLOTS}")
    bindings = {n: hex(c.one(kext_id, n)) for n in (f"__ZN{tag}C2EPK11OSMetaClass", f"__ZN{tag}D2Ev",
                                                     f"__ZN{tag}10gMetaClassE", f"__ZTV{tag}", *extra)}
    return {
        "kernelcache_sha256": c.sha256,
        "collection_slide": COLLECTION_SLIDE,
        "vtable": hex(vtable),
        "instance_size": hex(instance_size(c, kext_id, cls)),
        "slots": slots,
        "slot_names": names,
        "base_slots": BASE_SLOTS,
        "pure_target": hex(c.one(kext.KERNEL, "___cxa_pure_virtual")),
        "bindings": bindings,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--kernelcache", type=Path, required=True)
    ap.add_argument("--kext", required=True)
    ap.add_argument("--class", dest="cls", required=True)
    ap.add_argument("--bind", action="append", default=[], help="another symbol of the kext the driver calls")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args(argv)
    try:
        c = abi.Collection(kext.read_kernelcache(args.kernelcache))
        out = describe(c, args.kext, args.cls, args.bind)
    except abi.CheckError as e:
        print(f"read_class_abi: {e}", file=sys.stderr)
        return 1
    except (kext.InputError, OSError) as e:
        print(f"read_class_abi: {type(e).__name__}: {e}", file=sys.stderr)
        return 2
    abi.dump(args.out, out, 1, "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
