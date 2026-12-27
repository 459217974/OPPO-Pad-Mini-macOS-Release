#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Boot arguments added by hand survive an upgrade, and the release version has one source."""
from __future__ import annotations

import re
import sys
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_ota_manifest as bom  # noqa: E402
import prepare_esp_upgrade as peu  # noqa: E402

RELEASE = "cpus=8 debug=0x14e autologin=1"

TOML = """[boot]
default = "macos-stable"

[[entry]]
id = "macos-stable"
type = "xnu"
args = "cpus=8 aks-lock=0"

[[entry]]
id = "macos-next"
type = "xnu"
args = "cpus=8"
"""


def board_kernel_arg_keys() -> set[str]:
    def find(node):
        if isinstance(node, dict):
            for k, v in node.items():
                if k == "kernel_args":
                    return v
                found = find(v)
                if found:
                    return found
        return None

    args = find(tomllib.loads((ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8")))
    return {peu.boot_arg_key(a) for a in args}


class MergeBootArgs(unittest.TestCase):
    # TODO 400: an update replaced the arguments added by hand, such as aks-lock=0.
    def test_hand_added_arguments_stay(self) -> None:
        self.assertEqual(peu.merge_boot_args("cpus=8 debug=0x0 aks-lock=0 -v autologin=1", RELEASE),
                         "cpus=8 debug=0x14e autologin=1 aks-lock=0 -v")
        self.assertEqual(peu.merge_boot_args("cpus=8 debug=0x14e", RELEASE), RELEASE)

    def test_arguments_a_release_dropped_go(self) -> None:
        # v0.5.2's board.toml had ca-free-wakeup=1; the current one does not.
        self.assertEqual(peu.merge_boot_args("ca-free-wakeup=1 aks-lock=0", RELEASE), RELEASE + " aks-lock=0")
        self.assertEqual(peu.merge_boot_args("old=1 mine=2", RELEASE, frozenset({"old"})), RELEASE + " mine=2")
        # v0.2.5 set armcpu-diagnostics=1. An explicit vmm-hide replaces the kernel's built-in list, so it stays.
        self.assertEqual(peu.merge_boot_args("armcpu-diagnostics=1 vmm-hide=bluetoothd mine=1", RELEASE),
                         RELEASE + " vmm-hide=bluetoothd mine=1")

    def test_data_reset_is_never_carried_over(self) -> None:
        self.assertEqual(peu.merge_boot_args("data-reset=1 data-reset=0 mine=1", RELEASE), RELEASE + " mine=1")

    def test_too_long_for_darwinboot(self) -> None:
        with self.assertRaisesRegex(ValueError, "bytes"):
            peu.merge_boot_args("mine=" + "x" * 1000, RELEASE)

    def test_takes_the_entry_that_starts_now(self) -> None:
        self.assertEqual(peu.slot_args(TOML, "macos-next", RELEASE), RELEASE + " aks-lock=0")
        no_default = TOML.replace('default = "macos-stable"', "timeout = 3")
        self.assertEqual(peu.slot_args(no_default, "macos-next", RELEASE), RELEASE)
        patched, old = peu.patch_slot_toml(TOML, "macos-next", peu.slot_args(TOML, "macos-next", RELEASE))
        self.assertEqual(old, "cpus=8")
        self.assertEqual(peu.entry_args(patched, "macos-next"), RELEASE + " aks-lock=0")
        self.assertEqual(peu.entry_args(patched, "macos-stable"), "cpus=8 aks-lock=0")

    def test_picker_default_gives_the_args_of_the_entry_it_boots(self) -> None:
        picker = TOML.replace('default = "macos-stable"', 'default = "picker"\nfallback = "macos-stable"') + """
[[entry]]
id = "picker"
type = "efi"
path = "Picker/UniXNUPicker.efi"
args = "default=macos-stable timeout=3 rotate=90"
"""
        self.assertEqual(peu.start_entry(picker), "macos-stable")
        self.assertEqual(peu.slot_args(picker, "macos-next", RELEASE), RELEASE + " aks-lock=0")
        no_option = picker.replace('args = "default=macos-stable timeout=3 rotate=90"', 'args = "rotate=90"')
        self.assertEqual(peu.start_entry(no_option), "macos-next")
        self.assertEqual(peu.slot_args(no_option, "macos-next", RELEASE), RELEASE)
        other_efi = picker.replace("Picker/UniXNUPicker.efi", "Tools/ABL_normal.efi")
        self.assertIsNone(peu.start_entry(other_efi))
        self.assertEqual(peu.slot_args(other_efi, "macos-next", RELEASE), RELEASE)

    def test_retired_keys_match_the_updater_and_board(self) -> None:
        swift = (ROOT / "tools/tablet/OPDUpdater/OPDUpdaterCore.swift").read_text(encoding="utf-8")
        m = re.search(r"retiredBootArgKeys: Set<String> = \[([^\]]*)\]", swift)
        self.assertIsNotNone(m)
        self.assertEqual(set(re.findall(r'"([^"]+)"', m.group(1))), set(peu.RETIRED_BOOT_ARG_KEYS))
        self.assertFalse(peu.RETIRED_BOOT_ARG_KEYS & board_kernel_arg_keys(), "a retired key is back in board.toml")
        size = re.search(r"maxBootArgsBytes = (\d+)", swift)
        self.assertEqual(int(size.group(1)), peu.MAX_BOOT_ARGS_BYTES)


class ReleaseVersion(unittest.TestCase):
    def test_one_source(self) -> None:
        release = (ROOT / "board/opd2515/RELEASE").read_text(encoding="utf-8").strip()
        self.assertEqual(release, "v0.5.3-own.1")
        self.assertEqual(bom.read_tree_release(ROOT), release)
        # OPDSemVer: v<major>.<minor>.<patch>[-<prerelease>], newer than v0.5.2.
        self.assertRegex(release, r"^v\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?$")


if __name__ == "__main__":
    unittest.main()
