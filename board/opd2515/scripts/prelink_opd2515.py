#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Supply OPD2515's NFS data references to the standard XnuPrelink emitter."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

KERNEL = "com.apple.kernel"
NFS = "com.apple.filesystems.nfs"
TABLE = "_vttoif_tab"
# bsd/vfs/vfs_subr.c and bsd/sys/_types/_s_ifmt.h, indexed by enum vtype.
MODES = struct.pack("<9I", 0, 0o100000, 0o040000, 0o060000, 0o020000, 0o120000, 0o140000, 0o010000, 0o170000)


def table_address(image):
    symbols = image.symbols()
    found = [addr for addr, names in symbols.items() if TABLE in names]
    if len(found) != 1:
        raise ValueError("Expected one _vttoif_tab")
    base = found[0]
    section = image.section(base)
    if (base % 4 or not section or (section["segment"], section["name"]) != ("__DATA", "__data")
            or image.section(base + len(MODES) - 1) != section or image.read(base, len(MODES)) != MODES
            or any(base < addr < base + len(MODES) for addr in symbols)):
        raise ValueError("Unexpected _vttoif_tab layout or file modes")
    return base


def nfs_sites(nfs, fixups, base):
    def references(name):
        found = [s for s in nfs.sections if (s["segment"], s["name"]) == ("__DATA_CONST", name)]
        if len(found) != 1:
            raise ValueError(f"Expected one NFS {name} section")
        start = found[0]["va"]
        end = start + found[0]["size"]
        sites = sorted((site, fix[0] - base) for site, fix in fixups.items()
                       if start <= site < end and base <= fix[0] < base + len(MODES))
        if any(site % 8 or site + 8 > end for site, _ in sites):
            raise ValueError(f"Invalid NFS pointer in {name}")
        return sites

    # bsd/nfs/nfs_subs.c vtonfsv2_mode encodes VFIFO as VCHR, hence the second +16.
    refs = references("__const")
    if ([offset for _, offset in refs] != [0, 4, 8, 12, 16, 20, 24, 16]
            or any(site != refs[0][0] + 8 * i for i, (site, _) in enumerate(refs))):
        raise ValueError("Unexpected NFS vnode type references")
    got = references("__got")
    if len(got) != 1 or got[0][1] != 0 or got[0][0] in {site for site, _ in refs}:
        raise ValueError("Expected one direct NFS GOT reference to _vttoif_tab")
    # The leading VNON slot and the GOT bind by name. A site override takes
    # precedence over a symbol match, so protect both from overlapping fixtures.
    direct = {refs[0][0], got[0][0]}
    sites = [{"site": hex(site), "native_symbol": TABLE, "addend": offset,
              "evidence": f"{NFS} __DATA_CONST,__const references {TABLE}[{offset // 4}] at {base + offset:#x}. "
                          "Both file-mode tables match bsd/vfs/vfs_subr.c."}
             for site, offset in refs[1:]]
    return sites, direct


def bindings(image_type, raw, native):
    cache = image_type(raw)
    original = image_type(raw, cache.entries[KERNEL][1])
    nfs = image_type(raw, cache.entries[NFS][1])
    base = table_address(original)
    table_address(image_type(native))
    sites, direct = nfs_sites(nfs, cache.fixups(), base)
    inputs = {"kernelcache_sha256": hashlib.sha256(raw).hexdigest(), "entry": KERNEL}
    return {"inputs": inputs, "sites": sites}, direct


def stage(kit, dest, record, direct):
    """Give this invocation a private fixture directory. The kit is shared across builds."""
    fixtures = dest / "fixtures"
    fixtures.mkdir()
    slots = direct | {int(s["site"], 16) for s in record["sites"]}
    for path in (kit / "fixtures").glob("fileset-*-symbols.json"):
        data = json.loads(path.read_bytes())
        if all(data["inputs"].get(key) == value for key, value in record["inputs"].items()):
            if any(int(s["site"], 16) in slots for s in data.get("sites", [])):
                raise ValueError(f"NFS binding already supplied by {path.name}")
        shutil.copyfile(path, fixtures / path.name)
    with (fixtures / "fileset-opd2515-nfs-symbols.json").open("x") as output:
        json.dump(record, output)


def main():
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--prelinked", type=Path, required=True)
    args, _ = parser.parse_known_args()
    kit = Path(__file__).resolve().parents[1] / "kits/XnuPrelink"
    with tempfile.TemporaryDirectory(prefix="opd2515-prelink-") as temp:
        dest = Path(temp)
        for path in kit.glob("*.py"):
            shutil.copyfile(path, dest / path.name)
        sys.path.insert(0, str(dest))
        from kc_image import Image
        record, direct = bindings(Image, args.prelinked.read_bytes(), args.kernel.read_bytes())
        stage(kit, dest, record, direct)
        return subprocess.run([sys.executable, dest / "emit_prelink.py", *sys.argv[1:]]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
