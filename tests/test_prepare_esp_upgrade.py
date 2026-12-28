#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Boot arguments added by hand survive an upgrade, and the release version has one source."""
from __future__ import annotations

import re
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest import mock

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


class StageMenu(unittest.TestCase):
    def test_rollback_at_every_file_replacement(self) -> None:
        names = [Path("Payloads", n.replace("kernel.", "kernel-next.")) for n in peu.PAYLOAD_FILES]
        names.extend([Path("Payloads/SHA256SUMS-next.txt"), Path("kernel-args.txt"), Path("unixnu.toml")])

        def files(root: Path) -> dict[Path, bytes]:
            return {p.relative_to(root): p.read_bytes() for p in root.rglob("*") if p.is_file()}

        with tempfile.TemporaryDirectory() as td:
            out, stage = Path(td) / "out", Path(td) / "stage"
            for root in (out, stage):
                (root / "Payloads").mkdir(parents=True)
                for name in names:
                    (root / name).write_bytes((root.name + str(name)).encode())
            (out / "Payloads/kernel-stable.macho").write_bytes(b"stable")
            before, staged = files(out), files(stage)
            replace = Path.replace
            for fault in range(1, 2 * len(names) + 1):
                calls = 0

                def fail_once(src: Path, dst: Path) -> Path:
                    nonlocal calls
                    calls += 1
                    if calls == fault:
                        raise OSError("injected write failure")
                    if src.parent == stage / "Payloads":
                        self.assertFalse((out / "unixnu.toml").exists())
                    return replace(src, dst)

                with self.subTest(fault=fault), mock.patch.object(Path, "replace", fail_once):
                    with self.assertRaisesRegex(OSError, "injected write failure"):
                        peu._publish_slot(out, stage)
                    self.assertEqual(files(out), before)
                    self.assertEqual(files(stage), staged)
                    self.assertFalse(list(out.glob(".opd-previous-*")))
            peu._publish_slot(out, stage)
            self.assertEqual(files(out), {**before, **staged})

    def test_publish_leaves_linked_payloads_alone(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out, stage = root / "out", root / "stage"
            out.mkdir()
            stage.mkdir()
            (out / "Payloads").symlink_to(root, target_is_directory=True)
            with self.assertRaisesRegex(ValueError, "Payloads"):
                peu._publish_slot(out, stage)
            self.assertTrue((out / "Payloads").is_symlink())

    def test_esp_restage_checks_menu_before_replacing_outputs(self) -> None:
        import io

        def extract(_image: Path, dest: Path) -> str:
            for name in peu.PAYLOAD_FILES:
                (dest / name).write_bytes(b"new " + name.encode())
            return '[[entry]]\ntype = "xnu"\nargs = "-v generation=B"\n'

        def snapshot(folder: Path) -> dict[Path, bytes]:
            return {p.relative_to(folder): p.read_bytes() for p in folder.rglob("*") if p.is_file()}

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / "new.img"
            image.touch()
            prior = root / "previous.toml"
            prior.write_bytes(b'[[entry]]\r\nid = "macos-stable"\r\nargs = "stable"\r\n'
                              b'[[entry]]\r\nid = "macos-next"\r\nargs = "old"\r\n')
            bad = root / "bad.toml"
            bad.write_bytes(b"\xff")
            other = root / "other.toml"
            other.write_text('[[entry]]\nid = "other"\nargs = "old"\n', encoding="utf-8")

            def stage(out: Path, menu: Path, scale: int) -> tuple[int, str]:
                argv = ["prepare_esp_upgrade.py", str(image), "--out", str(out), "--slot", "next",
                        "--existing-toml", str(menu), "--set-ui-scale", str(scale), "--enable-boot-guard"]
                with (
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(sys, "stdout", io.StringIO()),
                    mock.patch.object(sys, "stderr", io.StringIO()) as err,
                    mock.patch.object(peu, "extract_ramdisk_bytes", return_value=b""),
                    mock.patch.object(peu, "extract_from_fat32", side_effect=extract),
                ):
                    return peu.main(), err.getvalue()

            missing = root / "missing.toml"
            for menu, scale, expected in ((missing, 4, 1), (other, 4, 1), (bad, 4, 1),
                                          (prior, 0, 2), (prior, 13, 2)):
                with self.subTest(menu=menu.name, scale=scale):
                    out = root / f"stage-{menu.name}-{scale}"
                    (out / "Payloads").mkdir(parents=True)
                    (out / "Payloads/kernel-next.macho").write_bytes(b"old kernel")
                    (out / "Payloads/SHA256SUMS-next.txt").write_bytes(b"old checksums")
                    (out / "kernel-args.txt").write_bytes(b"old args")
                    (out / "unixnu.toml").write_bytes(prior.read_bytes())
                    before = snapshot(out)
                    rc, error = stage(out, menu, scale)
                    self.assertEqual(rc, expected)
                    self.assertIn("ERROR:", error)
                    self.assertEqual(snapshot(out), before)

            fresh = root / "fresh"
            self.assertEqual(stage(fresh, missing, 4)[0], 1)
            self.assertFalse(fresh.exists())
            self.assertEqual(stage(fresh, prior, 4), (0, ""))
            doc = tomllib.loads((fresh / "unixnu.toml").read_text(encoding="utf-8"))
            self.assertEqual([e["args"] for e in doc["entry"]], ["stable", "-v generation=B old"])
            self.assertEqual(doc["ui"]["scale"], 4)
            self.assertEqual(doc["boot"]["fallback"], "macos-stable")
            self.assertEqual((fresh / "Payloads/kernel-next.macho").read_bytes(), b"new kernel.macho")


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

    def test_boot_arg_budget_is_in_bytes_with_or_without_user_tokens(self) -> None:
        full = "x" * 997 + "界"
        self.assertEqual(peu.merge_boot_args("", full), full)
        self.assertEqual(peu.merge_boot_args("x", "x" * 995 + "界"), "x" * 995 + "界 x")
        with self.assertRaisesRegex(ValueError, "1001 bytes"):
            peu.merge_boot_args("", full + "a")
        with self.assertRaisesRegex(ValueError, "1001 bytes"):
            peu.merge_boot_args("x", "x" * 996 + "界")
        for invalid in ['flag="', "flag=\\", "flag=\0", "flag=\n", "data-reset=1"]:
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                peu.merge_boot_args("", invalid)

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
