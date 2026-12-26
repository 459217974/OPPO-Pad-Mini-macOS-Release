#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""UniXNU restart-to-Android request (board/opd2515/unixnu-patches).

The patch adds RebootRequest.c/.h to UniXNULib and wires them into Config.c,
BootGuard.c and Main.c. These checks run without a UniXNU checkout: the new
files are taken out of the patch and built on the host with ASan and UBSan
against tests/unixnu_reboot_request_host_test.cpp; the edits to existing files
are checked in the patch text. With work/UniXNU present the patch must apply
there (or already be applied).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "board" / "opd2515" / "unixnu-patches"
PATCH = PATCH_DIR / "0001-boot-one-shot-restart-to-android.patch"
HOST_TEST = ROOT / "tests" / "unixnu_reboot_request_host_test.cpp"
SETUP_SH = ROOT / "scripts" / "setup_build.sh"
UNIXNU_DIR = ROOT / "work" / "UniXNU"
LIB = "package/UniXNUPkg/Library/UniXNULib"

HOST_BASE_H = """\
#ifndef HOST_BASE_H_
#define HOST_BASE_H_
#include <stddef.h>
#include <stdint.h>
typedef unsigned char BOOLEAN;
typedef uint8_t UINT8;
typedef uint32_t UINT32;
#define VOID void
#define IN
#define OUT
#define STATIC static
#define TRUE ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)
#endif
"""


def _added_lines(patch_text: str, path: str) -> list[str]:
    """The added lines of one file of the patch, without the leading '+'."""
    m = re.search(rf"^diff --git a/{re.escape(path)} b/{re.escape(path)}\n(.*?)(?=^diff --git |\Z)", patch_text, re.M | re.S)
    if m is None:
        return []
    return [line[1:] for line in m.group(1).splitlines() if line.startswith("+") and not line.startswith("+++")]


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
            exe = tmp_dir / "unixnu_reboot_request_host_test"
            cmd = [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                   "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                   "-I", str(inc), str(HOST_TEST), "-o", str(exe)]
            c = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
            self.assertEqual(c.returncode, 0, c.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("9 groups passed", r.stdout)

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
        for needle in ("Config->DefaultIndex = Config->AndroidIndex;", "Config->Timeout      = 0;"):
            self.assertIn(needle, taken)
            self.assertEqual(apply.count(needle), 1, needle)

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


if __name__ == "__main__":
    unittest.main()
