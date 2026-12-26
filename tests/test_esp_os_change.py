#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""prepare_esp_upgrade.py --os-change: unixnu.toml for a kernel of another macOS version."""
from __future__ import annotations

import contextlib
import io
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import prepare_esp_upgrade as peu

TEMPLATE = (ROOT / "board/opd2515/configs/unixnu.toml.template").read_text()
IMAGE = "cpus=8 -v vsync=120 new=1"
TABLET = "cpus=8 -v vsync=60 mine=1"
OLD = TEMPLATE.replace('args = "@KERNEL_ARGS@"', f'args = "{TABLET}"')


def addon(*names: str) -> bytes:
    """The format UniXNU's scripts/make-gpu-addon.py writes; the content of the files is not read here."""
    out = b""
    for number, name in enumerate(names):
        raw, body = name.encode() + b"\0", b"z" * (number * 3 + 1)
        out += struct.pack("<IIQQ", len(raw), 0o755, 1, len(body)) + raw + bytes(-len(raw) % 8) + body + bytes(-len(body) % 8)
    return b"NGPUADD2" + struct.pack("<IIQ", len(names), 0, 24 + len(out)) + out


ADRENO = "GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist"
NATIVE = "GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal"


class OsChangeTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        (self.tmp / "boot.img").write_bytes(b"x")
        self.out = self.tmp / "out"
        self.addon = addon(ADRENO)

    def run_tool(self, toml: str, *args: str, image: str = IMAGE) -> tuple[int, str]:
        (self.tmp / "old.toml").write_text(toml)

        def unpack(_ramdisk: Path, folder: Path) -> str:
            for name in peu.PAYLOAD_FILES:
                (folder / name).write_bytes(self.addon if name.endswith(".gpuaddon") else name.encode())
            return f'[[entry]]\nid = "xnu"\ntype = "xnu"\nargs = "{image}"\n'

        argv = ["prepare", str(self.tmp / "boot.img"), "--existing-toml", str(self.tmp / "old.toml"), "--out", str(self.out), *args]
        text = io.StringIO()
        with (patch.object(sys, "argv", argv), patch.object(peu, "extract_ramdisk_bytes", return_value=b""),
              patch.object(peu, "extract_from_fat32", unpack), contextlib.redirect_stdout(text), contextlib.redirect_stderr(text)):
            return peu.main(), text.getvalue()

    def first(self, toml: str = OLD, *args: str, **kwargs) -> tuple[int, str]:
        return self.run_tool(toml, "--slot", "next", "--os-change", "first-boot", "--os-label", "27.3.1 (build)", *args, **kwargs)

    def entries(self) -> tuple[dict, dict, dict]:
        config = tomllib.loads((self.out / "unixnu.toml").read_text())
        return config, *(next(e for e in config["entry"] if e["id"] == i) for i in ("macos-stable", "macos-next"))

    def test_first_boot(self) -> None:
        status, text = self.first()
        self.assertEqual(status, 0, text)
        config, stable, new = self.entries()
        self.assertEqual(config["boot"], {**tomllib.loads(OLD)["boot"], "default": "macos-next",
                                          "fallback": "macos-next"})
        self.assertEqual(new["args"], "cpus=8 -v vsync=60 mine=1 new=1 boot-guard-timeout=600")
        self.assertIn("27.3.1 (build)", new["title"])
        self.assertEqual(stable, tomllib.loads(OLD)["entry"][0])
        for line in ("vsync=60 (the image has vsync=120)", "mine=1 (not in the image)", "new=1 (only in the image)",
                     "macos-stable -> macos-next", "macos-stable does not start"):
            self.assertIn(line, text)

    def test_choices(self) -> None:
        self.assertEqual(self.first(OLD, "--drop-arg", "mine", "--image-arg", "vsync")[0], 0)
        self.assertEqual(self.entries()[2]["args"], "cpus=8 -v vsync=120 new=1 boot-guard-timeout=600")
        status, text = self.first(OLD, "--drop-arg", "typo")
        self.assertEqual(status, 1)
        self.assertIn("typo", text)
        self.assertFalse((self.out / "unixnu.toml").exists())

    def test_earlier_time_limit_is_replaced(self) -> None:
        self.assertEqual(self.first(OLD.replace("mine=1", "boot-guard-timeout=0"))[0], 0)
        self.assertEqual(self.entries()[2]["args"].count("boot-guard-timeout"), 1)

    def test_arguments_come_from_the_default_entry(self) -> None:
        head, tail = OLD.split('id = "macos-next"')
        toml = head + 'id = "macos-next"' + tail.replace("mine=1", "other=1")
        self.first(toml)
        self.assertIn("mine=1", self.entries()[2]["args"])
        self.first(toml.replace('default = "macos-stable"', 'default = "macos-next"'))
        self.assertIn("other=1", self.entries()[2]["args"])

    def test_data_reset_is_refused(self) -> None:
        self.assertEqual(self.first()[0], 0)
        for toml, image in ((OLD.replace("mine=1", "data-reset=1"), IMAGE), (OLD, IMAGE + " data-reset=2")):
            status, text = self.first(toml, image=image)
            self.assertEqual(status, 1)
            self.assertIn("data-reset", text)
            self.assertFalse((self.out / "unixnu.toml").exists())
        self.assertEqual(self.first(OLD.replace("mine=1", "data-reset=1"), "--drop-arg", "data-reset")[0], 0)
        self.assertNotIn("data-reset", self.entries()[2]["args"])

    def test_length_limit(self) -> None:
        fill = 1000 - len("cpus=8 -v vsync=60  new=1 boot-guard-timeout=600")
        self.assertEqual(self.first(OLD.replace("mine=1", "m" * fill))[0], 0)
        self.assertEqual(len(self.entries()[2]["args"]), 1000)
        status, text = self.first(OLD.replace("mine=1", "m" * (fill + 1)))
        self.assertEqual(status, 1)
        self.assertIn("1001 bytes", text)
        self.assertIn("new=1 (only in the image)", text)
        self.assertFalse((self.out / "unixnu.toml").exists())

    def test_gpu_driver_that_the_image_lacks(self) -> None:
        self.assertEqual(self.first()[0], 0)
        native = OLD.replace("mine=1", "agx-nmone=0 agx-nmv2=/")
        for step in (self.first, lambda toml: self.run_tool(toml, "--slot", "stable", "--promote-stable", "--os-change", "finish",
                                                            "--os-label", "x")):
            status, text = step(native)
            self.assertEqual(status, 1)
            self.assertIn("--drop-arg agx-nmone --drop-arg agx-nmv2", text)
            self.assertFalse((self.out / "unixnu.toml").exists())
        self.assertEqual(self.first(native, "--drop-arg", "agx-nmone", "--drop-arg", "agx-nmv2")[0], 0)
        self.assertNotIn("agx-nm", self.entries()[2]["args"])
        # Without agx-nmone=0 the kernel does not read the list.
        for unused in ("agx-nmv2=/", "agx-nmone=1 agx-nmv2=/", "agx-nmone=0", "agx-nmone=0 agx-nmv2="):
            self.assertEqual(self.first(OLD.replace("mine=1", unused))[0], 0, unused)
        self.addon = b"something else"
        self.assertEqual(self.first(native)[0], 1)
        self.addon = addon(ADRENO, NATIVE)
        self.assertEqual(self.first(native)[0], 0)
        self.assertIn("agx-nmone=0 agx-nmv2=/", self.entries()[2]["args"])

    def test_finish(self) -> None:
        self.first()
        toml = (self.out / "unixnu.toml").read_text()
        status, text = self.run_tool(toml, "--slot", "stable", "--promote-stable", "--os-change", "finish", "--os-label", "27.3.1 (build)")
        self.assertEqual(status, 0, text)
        config, stable, new = self.entries()
        self.assertEqual(config["boot"], tomllib.loads(OLD)["boot"])
        self.assertEqual((stable["args"], new["args"]), ("cpus=8 -v vsync=60 mine=1 new=1",) * 2)
        self.assertIn("27.3.1 (build)", stable["title"])

    def test_options_that_do_not_go_together(self) -> None:
        self.assertEqual(self.run_tool(OLD, "--slot", "next", "--os-change", "finish")[0], 2)
        self.assertEqual(self.run_tool(OLD, "--slot", "stable", "--promote-stable", "--os-change", "first-boot")[0], 2)
        self.assertEqual(self.run_tool(OLD, "--drop-arg", "x")[0], 2)
        self.assertEqual(self.run_tool(OLD, "--slot", "next", "--os-change", "first-boot")[0], 1)
        self.assertEqual(self.first("version = 1\n")[0], 1)

    def test_without_os_change_only_the_slot_changes(self) -> None:
        # The slot takes the image's arguments and keeps the ones added by hand (mine=1).
        status, text = self.run_tool(OLD, "--slot", "next")
        self.assertEqual(status, 0, text)
        config, stable, new = self.entries()
        self.assertEqual((config["boot"]["default"], stable["args"], new["args"]), ("macos-stable", TABLET, IMAGE + " mine=1"))


if __name__ == "__main__":
    unittest.main()
