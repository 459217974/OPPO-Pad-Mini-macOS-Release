#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the board's NFS roots and the vnode type references in the macOS filesets."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import tomllib
import unittest

BOARD = Path(__file__).resolve().parents[1] / "board/opd2515"
sys.path.insert(0, str(BOARD / "scripts"))
import prelink_opd2515 as prelink  # noqa: E402


class BoardTests(unittest.TestCase):
    def test_nfs_on_each_supported_build(self):
        config = tomllib.loads((BOARD / "board.toml").read_text())
        profiles = config["package"]["defconfig"]
        self.assertGreaterEqual(len(profiles), 2)
        for profile in profiles:
            with self.subTest(profile=profile):
                override = config.get("os_overrides", {}).get(profile, {}).get("kernel", {}).get("prelink", {})
                settings = {**config["kernel"]["prelink"], **override}
                args = settings["extra_args"]
                self.assertEqual(args[1::2].count("com.apple.filesystems.nfs"), 1)
                self.assertTrue(all(x == "--root" for x in args[::2]))
                self.assertEqual(settings["tool"], "scripts/prelink_opd2515.py")
                self.assertTrue((BOARD / settings["tool"]).is_file())


class VnodeTests(unittest.TestCase):
    # Chained __const slots from the two macOS collections, relative to the vnode table.
    VECTORS = (
        (0xFFFFFE0008ABEB68, 0xFFFFFE000C914890),
        (0xFFFFFE0008AC2FD8, 0xFFFFFE000C920890),
    )

    def references(self, first, table):
        from types import SimpleNamespace
        nfs = SimpleNamespace(sections=[
            {"segment": "__DATA_CONST", "name": "__const", "va": first - 16, "size": 112},
            {"segment": "__DATA_CONST", "name": "__got", "va": first + 128, "size": 8},
        ])
        fixups = {first + 128: (table,), first - 8: (table - 4,), first + 64: (table + 36,)}
        for i, slot in enumerate((0, 1, 2, 3, 4, 5, 6, 4)):
            fixups[first + i * 8] = (table + slot * 4,)
        return nfs, fixups

    def test_only_interior_refs_are_rebound(self):
        for first, table in self.VECTORS:
            nfs, fixups = self.references(first, table)
            sites, direct = prelink.nfs_sites(nfs, fixups, table)
            self.assertEqual(direct, {first, first + 128})
            self.assertEqual([int(v["site"], 16) - first for v in sites], [8, 16, 24, 32, 40, 48, 56])
            self.assertEqual([v["addend"] for v in sites], [4, 8, 12, 16, 20, 24, 16])
            self.assertTrue(all(v["native_symbol"] == "_vttoif_tab" and v["evidence"] for v in sites))

    def test_incomplete_or_ambiguous_array(self):
        for first, table in self.VECTORS:
            for i in range(8):
                site = first + 8 * i
                nfs, fixups = self.references(first, table)
                ptr = fixups.pop(site)
                with self.assertRaises(ValueError):
                    prelink.nfs_sites(nfs, fixups, table)
                fixups[site] = (table + 3,)
                with self.assertRaises(ValueError):
                    prelink.nfs_sites(nfs, fixups, table)
                del fixups[site]
                fixups[site + 1] = ptr
                with self.assertRaises(ValueError):
                    prelink.nfs_sites(nfs, fixups, table)
            nfs, fixups = self.references(first, table)
            fixups[first + 64] = (table + 4,)
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)
            nfs, fixups = self.references(first, table)
            nfs.sections[0]["size"] = 79
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)
            nfs.sections[0]["name"] = "__got"
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)

    def test_got_reference_is_direct_and_unambiguous(self):
        for first, table in self.VECTORS:
            nfs, fixups = self.references(first, table)
            del fixups[first + 128]
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)
            fixups[first + 128] = (table + 4,)
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)
            nfs.sections[1]["size"] = 16
            fixups[first + 128] = fixups[first + 136] = (table,)
            with self.assertRaises(ValueError):
                prelink.nfs_sites(nfs, fixups, table)

    def test_file_mode_table_must_match_xnu(self):
        from types import SimpleNamespace
        # VNON VREG VDIR VBLK VCHR VLNK VSOCK VFIFO VBAD in bsd/vfs/vfs_subr.c.
        modes = [0, 32768, 16384, 24576, 8192, 40960, 49152, 4096, 61440]
        base = 0x1000
        names = {base: ["_vttoif_tab"]}
        sec = {"segment": "__DATA", "name": "__data"}
        image = SimpleNamespace(symbols=lambda: names,
                                section=lambda addr: sec if base <= addr < base + 36 else None,
                                read=lambda addr, n: struct.pack("<9I", *modes)[addr - base:addr - base + n])
        self.assertEqual(prelink.table_address(image), base)
        for i in range(9):
            modes[i] += 1
            with self.assertRaises(ValueError):
                prelink.table_address(image)
            modes[i] -= 1
        for addr, label in ((base + 4, "_adjacent"), (base + 36, "_vttoif_tab")):
            names[addr] = [label]
            with self.assertRaises(ValueError):
                prelink.table_address(image)
            del names[addr]
        sec["segment"] = "__TEXT"
        with self.assertRaises(ValueError):
            prelink.table_address(image)
        names.clear()
        with self.assertRaises(ValueError):
            prelink.table_address(image)

    def test_private_fixture_does_not_shadow_kit_bindings(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            fixture = root / "kit/fixtures/fileset-other-symbols.json"
            fixture.parent.mkdir(parents=True)
            inputs = {"entry": "com.apple.kernel", "kernelcache_sha256": "a" * 64}
            site = {"site": "0x1234", "native_symbol": "_vttoif_tab", "addend": 4, "evidence": "test"}
            record = {"inputs": inputs, "sites": [site]}
            direct = {0x122c, 0x1400}
            for i, (digest, address, conflict) in enumerate((
                    ("a" * 64, "0x123c", False), ("b" * 64, "0x1234", False), ("a" * 64, "0x01234", True),
                    ("a" * 64, "0x122c", True), ("a" * 64, "0x1400", True), ("b" * 64, "0x1400", False))):
                content = json.dumps({"inputs": dict(inputs, kernelcache_sha256=digest),
                                      "sites": [dict(site, site=address)]})
                fixture.write_text(content)
                dest = root / str(i)
                dest.mkdir()
                if conflict:
                    with self.assertRaises(ValueError):
                        prelink.stage(root / "kit", dest, record, direct)
                else:
                    prelink.stage(root / "kit", dest, record, direct)
                    self.assertEqual((dest / "fixtures" / fixture.name).read_text(), content)
                    self.assertEqual(json.loads((dest / "fixtures/fileset-opd2515-nfs-symbols.json").read_text()), record)
                self.assertEqual(fixture.read_text(), content)
                self.assertEqual(list(fixture.parent.iterdir()), [fixture])


if __name__ == "__main__":
    unittest.main()
