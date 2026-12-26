#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""UniXNU restart-to-Android request (board/opd2515/unixnu-patches).

The patch adds RebootRequest.c/.h to UniXNULib and wires them into Config.c,
BootGuard.c and Main.c. These checks run without a UniXNU checkout: the new
files, and the [boot] android lines added to Config.c, are taken out of the
patch and built on the host with ASan and UBSan against
tests/unixnu_reboot_request_host_test.cpp; the other edits to existing files
are checked in the patch text. With work/UniXNU present the patch must apply
there (or already be applied).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "board" / "opd2515" / "unixnu-patches"
PATCH = PATCH_DIR / "0001-boot-one-shot-restart-to-android.patch"
HOST_TEST = ROOT / "tests" / "unixnu_reboot_request_host_test.cpp"
SETUP_SH = ROOT / "scripts" / "setup_build.sh"
DEPLOY_SH = ROOT / "scripts" / "deploy_esp_kernel.sh"
TEMPLATE = ROOT / "board" / "opd2515" / "configs" / "unixnu.toml.template"
UNIXNU_DIR = ROOT / "work" / "UniXNU"
LIB = "package/UniXNUPkg/Library/UniXNULib"

HOST_BASE_H = """\
#ifndef HOST_BASE_H_
#define HOST_BASE_H_
#include <stddef.h>
#include <stdint.h>
typedef unsigned char BOOLEAN;
typedef uint8_t UINT8;
typedef uint16_t CHAR16;
typedef uint32_t UINT32;
typedef char CHAR8;
typedef uintptr_t UINTN;
typedef intptr_t INTN;
#define VOID void
#define IN
#define OUT
#define CONST const
#define STATIC static
#define TRUE ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)
#define MAX_UINTN UINTPTR_MAX
#endif
"""


def _added_lines(patch_text: str, path: str) -> list[str]:
    """The added lines of one file of the patch, without the leading '+'."""
    m = re.search(rf"^diff --git a/{re.escape(path)} b/{re.escape(path)}\n(.*?)(?=^diff --git |\Z)", patch_text, re.M | re.S)
    if m is None:
        return []
    return [line[1:] for line in m.group(1).splitlines() if line.startswith("+") and not line.startswith("+++")]


def _added_hunk(patch_text: str, path: str, needle: str) -> str:
    """The added lines of the one hunk of a file of the patch that contains needle."""
    m = re.search(rf"^diff --git a/{re.escape(path)} b/{re.escape(path)}\n(.*?)(?=^diff --git |\Z)", patch_text, re.M | re.S)
    assert m is not None, path
    hunks = [h for h in re.split(r"^@@ .*\n", m.group(1), flags=re.M)[1:] if needle in h]
    assert len(hunks) == 1, (path, needle, len(hunks))
    return "".join(line[1:] + "\n" for line in hunks[0].splitlines() if line.startswith("+"))


def _function(text: str, name: str) -> str:
    start = text.index(f"\n{name} (")
    end = text.index("\n}\n", start)
    return text[start:end + 3]


class UniXnuRebootRequestTests(unittest.TestCase):
    def setUp(self) -> None:
        self.assertTrue(PATCH.is_file(), f"missing {PATCH}")
        self.patch = PATCH.read_text(encoding="utf-8")

    def _extract_new_files(self, dest: Path) -> None:
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env["GIT_CEILING_DIRECTORIES"] = str(dest.parent)
        for name in ("RebootRequest.c", "RebootRequest.h"):
            res = subprocess.run(
                ["git", "apply", f"--include={LIB}/{name}", str(PATCH)],
                cwd=dest, env=env, capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_host_behaviour_with_boot_guard(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("c++")
        if not cxx or not shutil.which("git"):
            self.skipTest("no C++ compiler or git")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            self._extract_new_files(tmp_dir)
            inc = tmp_dir / LIB
            (inc / "Base.h").write_text(HOST_BASE_H, encoding="utf-8")
            android = _added_hunk(self.patch, f"{LIB}/Config.c", 'TomlGetString (Boot, "android", NULL)')
            self.assertNotIn("return", android)
            (inc / "ConfigAndroid.inc").write_text(android, encoding="utf-8")
            exe = tmp_dir / "unixnu_reboot_request_host_test"
            cmd = [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                   "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                   "-I", str(inc), str(HOST_TEST), "-o", str(exe)]
            c = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
            self.assertEqual(c.returncode, 0, c.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("11 groups passed", r.stdout)

    def test_patch_only_adds(self) -> None:
        removed = [line for line in self.patch.splitlines() if line.startswith("-") and not line.startswith("---")]
        self.assertEqual(removed, [], "the request must not change existing UniXNU lines")

    def test_request_follows_boot_guard_prepare(self) -> None:
        self.assertRegex(
            self.patch,
            r" +UniXNUBootGuardPrepare \(&Config\);\n\+ +UniXNURebootRequestApply \(&Config\);\n",
        )

    def test_write_path_only_reaches_restart_reason(self) -> None:
        added = "\n".join(_added_lines(self.patch, f"{LIB}/BootGuard.c"))
        self.assertNotIn("BgSpmiWriteCell", added)
        self.assertNotIn("BG_SDAM_CELL_OFF", added)
        write = _function(added + "\n", "BgRebootReasonWrite")
        self.assertIn("(UINT32)UNIXNU_RR_SDAM_REG << 4", write)
        self.assertEqual(len(re.findall(r"ChnBase \+ 0x00ULL", write)), 1)
        header = "\n".join(_added_lines(self.patch, f"{LIB}/RebootRequest.h"))
        self.assertRegex(header, r"#define UNIXNU_RR_SDAM_REG +0x48U")
        self.assertRegex(header, r"#define UNIXNU_RR_REASON_ANDROID +0x3EU")

    def test_apply_changes_this_start_only_when_taken(self) -> None:
        added = "\n".join(_added_lines(self.patch, f"{LIB}/BootGuard.c")) + "\n"
        apply = _function(added, "UniXNURebootRequestApply")
        self.assertIn("!Config->AndroidRequest", apply)
        self.assertIn("UniXNUGetBootRamDiskHandle () != NULL", apply)
        taken = apply[apply.index("if (Result == UniXNURebootRequestTaken) {"):apply.index("} else if (Result == UniXNURebootRequestDropped)")]
        begin = "UniXNURebootRequestOneShotBegin (&mBgOneShot, Config->AndroidIndex, &Config->DefaultIndex, &Config->Timeout);"
        self.assertIn(begin, taken)
        self.assertEqual(added.count("UniXNURebootRequestOneShotBegin ("), 1)
        self.assertNotIn("Config->DefaultIndex =", added)
        self.assertNotIn("Config->Timeout =", added)
        self.assertIn("STATIC UNIXNU_RR_ONE_SHOT  mBgOneShot;", added)
        returned = _function(added, "UniXNURebootRequestReturned")
        self.assertIn("UniXNURebootRequestOneShotEnd (&mBgOneShot, EntryIndex, &Config->DefaultIndex, &Config->Timeout)", returned)

    def test_menu_puts_default_back_after_the_entry_returns(self) -> None:
        # Right after UniXNUBootEntry, before the exit action returns and before the menu runs again.
        self.assertRegex(
            self.patch,
            r" +Status = UniXNUBootEntry \(ImageHandle, &Config, &BootCopy\);\n"
            r"\+ +UniXNURebootRequestReturned \(&Config, Index\);\n"
            r" +if \(\(Entry->Type == UniXNUEntryAction\) && \(Entry->Action == UniXNUActionExit\)\) \{\n",
        )

    def test_config_accepts_only_efi_entry_without_confirm(self) -> None:
        added = "\n".join(_added_lines(self.patch, f"{LIB}/Config.c"))
        self.assertIn('TomlGetString (Boot, "android", NULL)', added)
        self.assertIn("Config->AndroidRequest = FALSE;", added)
        self.assertIn("Config->Entries[Index].Type == UniXNUEntryEfi", added)
        self.assertIn("Config->Entries[Index].Confirm != NULL", added)
        self.assertIn("UniXNURebootRequestTargetOk", added)
        inf = _added_lines(self.patch, f"{LIB}/UniXNULib.inf")
        self.assertEqual([line.strip() for line in inf], ["RebootRequest.c", "RebootRequest.h"])

    def test_setup_build_applies_patches_once(self) -> None:
        text = SETUP_SH.read_text(encoding="utf-8")
        self.assertIn('UNIXNU_PATCH_DIR="$ROOT/board/opd2515/unixnu-patches"', text)
        self.assertIn('apply --reverse --check "$patch"', text)
        self.assertIn('apply --check "$patch"', text)
        res = subprocess.run(["bash", "-n", str(SETUP_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)

    def test_applies_to_local_unixnu_checkout(self) -> None:
        if not (UNIXNU_DIR / LIB / "BootGuard.c").is_file() or not shutil.which("git"):
            self.skipTest("work/UniXNU not checked out")
        fwd = subprocess.run(["git", "-C", str(UNIXNU_DIR), "apply", "--check", str(PATCH)], capture_output=True, text=True)
        rev = subprocess.run(["git", "-C", str(UNIXNU_DIR), "apply", "--reverse", "--check", str(PATCH)], capture_output=True, text=True)
        self.assertTrue(fwd.returncode == 0 or rev.returncode == 0, fwd.stderr + rev.stderr)
        # UniXNUBootGuardOnLaunch must keep ignoring non-xnu entries: the Android entry leaves the cell alone.
        on_launch = _function((UNIXNU_DIR / LIB / "BootGuard.c").read_text(encoding="utf-8"), "UniXNUBootGuardOnLaunch")
        self.assertIn("(Config->Entries[EntryIndex].Type != UniXNUEntryXnu)", on_launch)


INSTALLED = """\
version = 1

[boot]
timeout = 3
default = "macos-next"
android = "opd-android" # restart-to-Android requests

[[entry]]
id = "macos-next"
type = "xnu"
path = "Payloads/kernel-next.macho"

[[entry]]
id = "opd-android"
title = "Android (ABL_normal)"
type = "efi"
path = "Tools/ABL_normal.efi"
"""


class KeepAndroidOnStableDeployTests(unittest.TestCase):
    """scripts/keep_unixnu_android.py, run by deploy_esp_kernel.sh --slot stable before it replaces unixnu.toml."""

    @classmethod
    def setUpClass(cls) -> None:
        sys.path.insert(0, str(ROOT / "scripts"))
        import keep_unixnu_android

        cls.mod = keep_unixnu_android
        cls.template = TEMPLATE.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "-v")

    def _esp(self, tmp: str, with_abl: bool = True) -> Path:
        unixnu = Path(tmp) / "EFI" / "UniXNU"
        (unixnu / "Tools").mkdir(parents=True)
        if with_abl:
            (unixnu / "Tools" / "ABL_normal.efi").write_bytes(b"MZ")
        return unixnu

    def test_template_has_no_android_entry(self) -> None:
        # ABL_normal.efi is copied from the tablet; nothing in the repository puts it on unixnu_esp.
        tmpl = tomllib.loads(self.template)
        self.assertNotIn("android", tmpl["boot"])
        self.assertFalse(any(e.get("type") == "efi" for e in tmpl["entry"]))

    def test_key_and_entry_are_kept(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            text, note = self.mod.carry_android(self.template, INSTALLED, self._esp(tmp))
        self.assertIn("kept", note)
        out = tomllib.loads(text)
        tmpl = tomllib.loads(self.template)
        self.assertEqual(out["boot"].pop("android"), "opd-android")
        self.assertEqual(out["boot"], tmpl["boot"])
        self.assertEqual(out["entry"][:-1], tmpl["entry"])
        self.assertEqual(out["entry"][-1], {"id": "opd-android", "title": "Android (ABL_normal)", "type": "efi",
                                            "path": "Tools/ABL_normal.efi"})
        # Running it again on its own output adds nothing.
        with tempfile.TemporaryDirectory() as tmp:
            again, note = self.mod.carry_android(text, INSTALLED, self._esp(tmp))
        self.assertEqual(again, text)
        self.assertIn("already sets", note)

    def test_not_kept_when_unusable(self) -> None:
        cases = {
            "no key": INSTALLED.replace('android = "opd-android" # restart-to-Android requests\n', ""),
            "id not found": INSTALLED.replace('android = "opd-android"', 'android = "android"'),
            "xnu entry": INSTALLED.replace('android = "opd-android"', 'android = "macos-next"'),
            "confirm": INSTALLED.replace('path = "Tools/ABL_normal.efi"\n', 'path = "Tools/ABL_normal.efi"\nconfirm = "Sure?"\n'),
            "outside": INSTALLED.replace('"Tools/ABL_normal.efi"', '"../ABL_normal.efi"'),
            "rooted": INSTALLED.replace('"Tools/ABL_normal.efi"', '"\\\\Tools\\\\ABL_normal.efi"'),
            "broken": INSTALLED + "[boot\n",
        }
        for name, installed in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                text, note = self.mod.carry_android(self.template, installed, self._esp(tmp))
                self.assertEqual(text, self.template, note)
        with tempfile.TemporaryDirectory() as tmp:
            text, note = self.mod.carry_android(self.template, INSTALLED, self._esp(tmp, with_abl=False))
        self.assertEqual(text, self.template)
        self.assertIn("not under", note)
        # A different entry with the same id in the new file is left alone.
        other = self.template + '\n[[entry]]\nid = "opd-android"\ntype = "action"\naction = "reset"\n'
        with tempfile.TemporaryDirectory() as tmp:
            text, note = self.mod.carry_android(other, INSTALLED, self._esp(tmp))
        self.assertEqual(text, other)
        self.assertIn("different entry", note)

    def test_windows_separators_in_path(self) -> None:
        installed = INSTALLED.replace('"Tools/ABL_normal.efi"', '"Tools\\\\ABL_normal.efi"')
        with tempfile.TemporaryDirectory() as tmp:
            text, _ = self.mod.carry_android(self.template, installed, self._esp(tmp))
        self.assertEqual(tomllib.loads(text)["entry"][-1]["path"], "Tools\\ABL_normal.efi")

    def test_cli_rewrites_only_on_change(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            unixnu = self._esp(tmp)
            old, new = unixnu / "unixnu.toml", Path(tmp) / "new.toml"
            old.write_text(INSTALLED, encoding="utf-8")
            new.write_text(self.template, encoding="utf-8")
            script = ROOT / "scripts" / "keep_unixnu_android.py"
            res = subprocess.run([sys.executable, str(script), str(old), str(new), str(unixnu)],
                                 capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(tomllib.loads(new.read_text(encoding="utf-8"))["boot"]["android"], "opd-android")

    def test_deploy_runs_it_before_a_stable_overwrite(self) -> None:
        text = DEPLOY_SH.read_text(encoding="utf-8")
        call = text.index('python3 "${REPO_ROOT}/scripts/keep_unixnu_android.py"')
        guard = text.rindex('if [[ -f "${ESP_UNIXNU}/unixnu.toml" && "${SLOT}" == "stable" ]]; then', 0, call)
        write = text.index('cp "${TMP_EXTRACT}/unixnu.toml" "${ESP_UNIXNU}/unixnu.toml.tmp"')
        self.assertLess(guard, call)
        self.assertLess(call, write)
        self.assertIn('"${ESP_UNIXNU}/unixnu.toml" "${TMP_EXTRACT}/unixnu.toml" "${ESP_UNIXNU}"', text[call:write])
        res = subprocess.run(["bash", "-n", str(DEPLOY_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)


if __name__ == "__main__":
    unittest.main()
