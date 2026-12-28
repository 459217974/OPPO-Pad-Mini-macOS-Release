#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""UniXNU boot picker (board/opd2515/unixnu-patches/0002-boot-picker.patch).

The patch adds UniXNUPicker.efi: UniXNU built with PcdUniXNUPickerMode, started
from the UniXNU menu as an efi entry. These checks run without a UniXNU checkout:
the drawing and menu-model sources (pure C, no UEFI headers) are taken out of the
patch and built on the host with ASan and UBSan against
tests/unixnu_boot_picker_host_test.c and tools/boot-picker/render_preview.c; the
edits to existing UniXNU files are checked in the patch text. With work/UniXNU
present both patches must apply there (or already be applied), and with the Noto
fonts in work/fonts-noto the font header must come out of
tools/boot-picker/gen_picker_font.py unchanged.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "board" / "opd2515" / "unixnu-patches"
PATCH = PATCH_DIR / "0002-boot-picker.patch"
FIRST = PATCH_DIR / "0001-boot-one-shot-restart-to-android.patch"
HOST_TEST = ROOT / "tests" / "unixnu_boot_picker_host_test.c"
RENDERER = ROOT / "tools" / "boot-picker" / "render_preview.c"
FONT_TOOL = ROOT / "tools" / "boot-picker" / "gen_picker_font.py"
FONT_DIR = ROOT / "work" / "fonts-noto"
TEMPLATES = (ROOT / "board" / "opd2515" / "configs" / "unixnu.toml.template",
             ROOT / "releases" / "efi" / "unixnu.toml.template")
UNIXNU_DIR = ROOT / "work" / "UniXNU"
PKG = "package/UniXNUPkg"
LIB = f"{PKG}/Library/UniXNULib"
SHARED = ("PickerDraw.c", "PickerDraw.h", "PickerFont.h", "PickerModel.h")
SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def _file_diff(patch_text: str, path: str) -> str:
    m = re.search(rf"^diff --git a/{re.escape(path)} b/{re.escape(path)}\n(.*?)(?=^diff --git |\Z)", patch_text, re.M | re.S)
    assert m is not None, path
    return m.group(1)


def _added(patch_text: str, path: str) -> str:
    return "\n".join(line[1:] for line in _file_diff(patch_text, path).splitlines()
                     if line.startswith("+") and not line.startswith("+++"))


def _removed(patch_text: str) -> list[str]:
    body = patch_text[patch_text.index("\ndiff --git "):].split("\n-- \n")[0]
    return [line[1:] for line in body.splitlines() if line.startswith("-") and not line.startswith("---")]


def _function(text: str, name: str) -> str:
    start = text.index(f"\n{name} (")
    end = text.index("\n}\n", start)
    return text[start:end + 3]


def _extract(dest: Path) -> Path:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env["GIT_CEILING_DIRECTORIES"] = str(dest.parent)
    res = subprocess.run(["git", "apply", *(f"--include={LIB}/{name}" for name in SHARED), str(PATCH)],
                         cwd=dest, env=env, capture_output=True, text=True, timeout=60)
    assert res.returncode == 0, res.stderr
    return dest / LIB


class UniXnuBootPickerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.assertTrue(PATCH.is_file(), f"missing {PATCH}")
        self.patch = PATCH.read_text(encoding="utf-8")

    def _cc(self) -> str:
        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("no C compiler or git")
        return cc

    def test_host_behaviour(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory() as tmp:
            inc = _extract(Path(tmp))
            exe = Path(tmp) / "unixnu_boot_picker_host_test"
            c = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", *SANITIZE,
                                "-I", str(inc), str(HOST_TEST), "-o", str(exe)],
                               capture_output=True, text=True, timeout=300)
            self.assertEqual(c.returncode, 0, c.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("11 groups passed", r.stdout)

    def test_preview_frames(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory() as tmp:
            inc = _extract(Path(tmp))
            exe = Path(tmp) / "render_preview"
            c = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", *SANITIZE,
                                "-I", str(inc), str(RENDERER), "-o", str(exe)],
                               capture_output=True, text=True, timeout=300)
            self.assertEqual(c.returncode, 0, c.stderr)
            out = Path(tmp) / "frames"
            out.mkdir()
            r = subprocess.run([str(exe), str(out)], capture_output=True, text=True, timeout=600)
            self.assertEqual(r.returncode, 0, r.stderr)
            frames = sorted(out.glob("*.ppm"))
            self.assertEqual(len(frames), 11)
            for ppm in frames:
                head = ppm.read_bytes()[:20].split(b"\n")
                size = (1680, 2520) if ppm.name.startswith("portrait") else (2520, 1680)
                self.assertEqual(head[:3], [b"P6", f"{size[0]} {size[1]}".encode(), b"255"], ppm.name)

    def test_shared_sources_are_portable(self) -> None:
        for name in ("PickerDraw.c", "PickerDraw.h", "PickerModel.h"):
            text = _added(self.patch, f"{LIB}/{name}")
            # UniXNU builds with -mno-implicit-float: integer arithmetic only.
            self.assertIsNone(re.search(r"\b(float|double)\b", text), name)
            self.assertNotRegex(text, r"#include\s*<(Uefi|Library|Protocol)", name)
        font = _added(self.patch, f"{LIB}/PickerFont.h")
        self.assertIn("SPDX-License-Identifier: OFL-1.1", font)
        self.assertIn("Noto Sans CJK", font)

    def test_picker_is_a_second_module(self) -> None:
        dec = _added(self.patch, f"{PKG}/UniXNUPkg.dec")
        self.assertRegex(dec, r"gUniXNUPkgTokenSpaceGuid\.PcdUniXNUPickerMode\|FALSE\|BOOLEAN\|")
        dsc = _added(self.patch, f"{PKG}/UniXNUPkg.dsc")
        self.assertRegex(dsc, r"UniXNUPkg/Application/UniXNU/UniXNUPicker\.inf \{\n\s*<PcdsFixedAtBuild>\n"
                              r"\s*gUniXNUPkgTokenSpaceGuid\.PcdUniXNUPickerMode\|TRUE\n\s*\}")
        self.assertEqual(self.patch.count("PcdUniXNUPickerMode|TRUE"), 1)
        inf = _added(self.patch, f"{PKG}/Application/UniXNU/UniXNUPicker.inf")
        self.assertRegex(inf, r"BASE_NAME\s+= UniXNUPicker\n")
        self.assertIn("UniXNU.c", inf)
        build = _added(self.patch, "package/build.sh")
        self.assertRegex(build, r"for m in UniXNU UniXNUPicker ")
        main = _added(self.patch, f"{LIB}/Main.c")
        self.assertIn("PcdGetBool (PcdUniXNUPickerMode) ? UniXNUPickerRun (&Ui, &Config, Countdown) : "
                      "UniXNUMenuRun (&Ui, &Config, Countdown)", main)

    def test_picker_does_not_install_firmware_state_again(self) -> None:
        # Slices, drivers and ACPI tables of the parent UniXNU stay installed while the picker runs.
        main = _added(self.patch, f"{LIB}/Main.c")
        self.assertRegex(main, r"if \(PcdGetBool \(PcdUniXNUPickerMode\)\) \{(.|\n)*?\} else \{\n"
                               r"\s*UniXNUPublishSlices \(&Config\);(.|\n)*?"
                               r"UniXNUInjectDrivers \(ImageHandle, &Config, &Stats\);\n"
                               r"\s*UniXNUInjectAcpi \(&Config, &Stats\);\n\s*\}")
        for call in ("UniXNUPublishSlices (&Config);", "UniXNUInjectDrivers (ImageHandle, &Config, &Stats);",
                     "UniXNUInjectAcpi (&Config, &Stats);"):
            self.assertIn("  " + call, _removed(self.patch))

    def test_self_entry_is_left_out_and_refused(self) -> None:
        config = _added(self.patch, f"{LIB}/Config.c")
        self.assertIn("UniXNUEntryIsSelf (Config, &Config->Entries[Index])", config)
        self.assertIn("Config->DefaultIsSelf = TRUE;", config)
        is_self = _function(config + "\n", "UniXNUEntryIsSelf")
        self.assertIn("Entry->Volume == Config->SelfDevice", is_self)
        self.assertIn("pkm_same_path", is_self)
        # The picker matches its own path on any volume; only the UniXNU build needs the volume.
        self.assertRegex(is_self, r"PcdGetBool \(PcdUniXNUPickerMode\) \|\|\s*\(\(Config->SelfDevice != NULL\) && "
                                  r"\(Entry->Volume == Config->SelfDevice\)\)")
        # Its own path comes from the file path nodes alone, read without assuming alignment.
        set_self = _function(config + "\n", "SetSelf")
        self.assertIn("DevicePathSubType (Node) == MEDIA_FILEPATH_DP", set_self)
        self.assertIn("CopyMem (&Char,", set_self)
        self.assertNotIn("ConvertDevicePathToText", set_self)
        boot = _added(self.patch, f"{LIB}/Boot.c")
        self.assertRegex(boot, r"if \(UniXNUEntryIsSelf \(Config, Entry\)\) \{(.|\n)*?return EFI_ALREADY_STARTED;")
        # Only the "not found" error is relaxed when the default named the picker itself.
        self.assertIn("    if (Index == Config->EntryCount) {", _removed(self.patch))
        self.assertIn("if ((Index == Config->EntryCount) && !Config->DefaultIsSelf) {", config)

    def test_picker_leaves_restart_requests_alone(self) -> None:
        options = _function(_added(self.patch, f"{LIB}/Config.c") + "\n", "PickerOptions")
        self.assertIn("Config->AndroidRequest = FALSE;", options)
        self.assertIn("pkm_parse_options", options)
        self.assertIn("Config->Entries[Index].Confirm == NULL", options)
        self.assertNotIn("BootGuard", _added(self.patch, f"{LIB}/UiPicker.c"))

    def test_load_option_default_only_when_toml_default_is_the_picker(self) -> None:
        # [boot] default is what the updater rewrites; default= must not override it.
        options = _function(_added(self.patch, f"{LIB}/Config.c") + "\n", "PickerOptions")
        self.assertIn("if ((Id[0] != '\\0') && !Config->DefaultIsSelf) {", options)
        ignored = options.index("!Config->DefaultIsSelf) {")
        self.assertLess(ignored, options.index("Config->DefaultIndex = Index;"))

    def test_load_option_timeout_follows_the_default_rule(self) -> None:
        # timeout= applies under the same rule as default=. A toml timeout of 0
        # (the first UniXNU boots its default at once) never makes the picker
        # boot at once: not as the default, and not when chosen by hand.
        options = _function(_added(self.patch, f"{LIB}/Config.c") + "\n", "PickerOptions")
        self.assertRegex(options, r"if \(\(Timeout != PICKER_NO_TIMEOUT\) && !Config->DefaultIsSelf\) \{\n"
                                  r".*\n\s*Timeout = PICKER_NO_TIMEOUT;\n")
        self.assertRegex(options, r"if \(Timeout != PICKER_NO_TIMEOUT\) \{\n\s*Config->Timeout = \(INTN\)Timeout;\n"
                                  r"\s*\} else if \(Config->Timeout == 0\) \{\n"
                                  r"\s*Config->Timeout = PICKER_DEFAULT_TIMEOUT;")
        self.assertIn("#define PICKER_DEFAULT_TIMEOUT  5", _added(self.patch, f"{LIB}/Config.c"))

    def test_frame_buffers_freed_before_returning(self) -> None:
        # The chosen entry (xnu, ABL_normal.efi) starts after UniXNUPickerRun() returns.
        ui = _added(self.patch, f"{LIB}/UiPicker.c")
        self.assertRegex(ui, r"\nDone:\n  PickerFreeBuffers \(\);\n")
        self.assertRegex(ui, r"\nTextMenu:\n  PickerFreeBuffers \(\);\n")
        run = _function(ui + "\n", "UniXNUPickerRun")
        self.assertEqual(len(re.findall(r"^  return ", run, re.M)), 2)  # Done, TextMenu

    def test_ramdisk_from_parent_is_reused(self) -> None:
        ramdisk = _added(self.patch, f"{LIB}/BootRamDisk.c")
        self.assertIn("gBS->LocateDevicePath (&gEfiBlockIoProtocolGuid, &Remaining, &Handle)", ramdisk)
        self.assertIn("IsDevicePathEnd (Remaining)", ramdisk)
        self.assertIn("mBootRamDiskHandle = Handle;", ramdisk)
        self.assertIn("return EFI_ALREADY_STARTED;", ramdisk)

    def test_patch_removes_only_known_lines(self) -> None:
        self.assertEqual(_removed(self.patch), [
            "    return Status;",
            "    if (Index == Config->EntryCount) {",
            "  UniXNUConnectAll ();",
            "  UniXNUInstallBootRamDisk ();",
            "  UniXNUConnectAll ();",
            "  UniXNUPublishSlices (&Config);",
            "",
            "  //",
            "  // Drivers before the UI: an injected driver may provide the display or",
            "  // the input device the menu needs.",
            "  //",
            "  UniXNUInjectDrivers (ImageHandle, &Config, &Stats);",
            "  UniXNUInjectAcpi (&Config, &Stats);",
            "    Index  = UniXNUMenuRun (&Ui, &Config, Countdown);",
            "for m in UniXNU UniXNUDxe UniXNURamDiskDxe HelloPayload SampleDriver XnuTest; do",
        ])

    def test_picker_skips_connect_all_and_starts_black(self) -> None:
        # The parent connected the controllers during the same boot; the picker blanks the screen first.
        main = _added(self.patch, f"{LIB}/Main.c")
        self.assertRegex(main, r"if \(PcdGetBool \(PcdUniXNUPickerMode\)\) \{\n(\s*//.*\n)*"
                               r"\s*UniXNUPickerClearScreen \(\);\n\s*UniXNUInstallBootRamDisk \(\);\n"
                               r"\s*\} else \{\n\s*UniXNUConnectAll \(\);\n\s*UniXNUInstallBootRamDisk \(\);\n"
                               r"\s*UniXNUConnectAll \(\);\n\s*\}")

    def test_console_none_is_for_the_parent(self) -> None:
        # [ui] console = "none" hides the release UniXNU; only the picker build turns it back to "auto".
        config = _added(self.patch, f"{LIB}/Config.c")
        options = _function(config + "\n", "PickerOptions")
        self.assertRegex(options, r"if \(Config->Console == UniXNUConsoleNone\) \{\n\s*Config->Console = UniXNUConsoleAuto;")
        self.assertEqual(config.count("UniXNUConsoleNone"), 1)

    def test_boot_menu_stays_in_the_picker(self) -> None:
        # The parent may draw nothing, so an exit entry toggles the picker's own text menu instead of returning.
        main = _added(self.patch, f"{LIB}/Main.c")
        self.assertIn("Index = UniXNUMenuRun (&Ui, &Config, FALSE);", main)
        self.assertRegex(main, r"if \(PcdGetBool \(PcdUniXNUPickerMode\) && \(Entry->Type == UniXNUEntryAction\) && "
                               r"\(Entry->Action == UniXNUActionExit\)\) \{(.|\n)*?TextMenu\s*= !TextMenu;(.|\n)*?continue;")
        toggle = main.index("TextMenu      = !TextMenu;")
        self.assertLess(toggle, main.index("UniXNUBootGuardOnLaunch") if "UniXNUBootGuardOnLaunch" in main else len(main))
        options = _function(_added(self.patch, f"{LIB}/Config.c") + "\n", "PickerOptions")
        self.assertIn('AllocateCopyPool (sizeof (L"Startup Disk"), L"Startup Disk")', options)

    def test_loader_log_is_silenced_for_xnu(self) -> None:
        ui = _added(self.patch, f"{LIB}/UiPicker.c")
        screen = _function(ui + "\n", "UniXNUPickerBootScreen")
        self.assertRegex(screen, r"Gop      = PickerFindGop \(\);\n  PickerBlack \(Gop\);")
        self.assertIn("(Gop == NULL)", screen)
        self.assertIn("(Entry->Type != UniXNUEntryXnu)", screen)
        self.assertIn("PickerVerbose (Entry->Args)", screen)
        self.assertIn("gST->ConOut  = &mSilentOut;", screen)
        self.assertIn("gST->StdErr  = &mSilentOut;", screen)
        self.assertLess(screen.index("PickerVerbose"), screen.index("gST->ConOut  = &mSilentOut;"))
        self.assertIn("PickerTableChanged ();", screen)
        back = _function(ui + "\n", "UniXNUPickerBootReturned")
        self.assertIn("gST->ConOut = mShownConOut;", back)
        self.assertIn("gST->StdErr = mShownStdErr;", back)
        self.assertIn("PickerTableChanged ();", back)
        crc = _function(ui + "\n", "PickerTableChanged")
        self.assertIn("gST->Hdr.CRC32 = 0;", crc)
        self.assertIn("gBS->CalculateCrc32 ((UINT8 *)&gST->Hdr, gST->Hdr.HeaderSize, &gST->Hdr.CRC32);", crc)
        # The loader finds the GOP through ConsoleOutHandle, which stays.
        self.assertNotRegex(ui, r"ConsoleOutHandle\s*=[^=]")
        self.assertIn("UniXNULogText (String);", _function(ui + "\n", "SilentOutputString"))
        # UniXNUBootEntry() silences after the self check and restores on every path through Done.
        boot = _added(self.patch, f"{LIB}/Boot.c")
        self.assertRegex(boot, r"return EFI_ALREADY_STARTED;\n  \}\n\n  if \(PcdGetBool \(PcdUniXNUPickerMode\)\) \{\n"
                               r"\s*UniXNUPickerBootScreen \(Entry\);")
        self.assertRegex(_file_diff(self.patch, f"{LIB}/Boot.c"),
                         r"\n\+  if \(PcdGetBool \(PcdUniXNUPickerMode\)\) \{\n\+    UniXNUPickerBootReturned \(\);\n"
                         r"\+  \}\n\+\n   return Status;\n \}")

    def test_device_tree_failure_restores_the_console(self) -> None:
        # Every path after UniXNUPickerBootScreen() reaches Done, where UniXNUPickerBootReturned() runs.
        diff = _file_diff(self.patch, f"{LIB}/Boot.c")
        self.assertRegex(diff, r"Status = UniXNUPrepareDeviceTree \(Config, Entry, &Fdt, &FdtSize\);\n"
                               r"   if \(EFI_ERROR \(Status\)\) \{\n-    return Status;\n\+    goto Done;\n")

    def test_log_shown_when_chosen_by_hand_or_after_a_failure(self) -> None:
        # The quiet start has a way back on a device without a serial port: the text boot menu, and Boot Guard.
        main = _added(self.patch, f"{LIB}/Main.c")
        reason = _function(main + "\n", "PickerLogReason")
        self.assertRegex(reason, r"if \(FromTextMenu\) \{\n\s*return \"chosen in the text boot menu\";")
        self.assertRegex(reason, r"if \(Config->BootGuardTripped\) \{\n\s*return ")
        self.assertRegex(reason, r"if \(\(Config->BootGuardFailCount > 0\) && \(Index != Config->FallbackIndex\)\) \{\n\s*return ")
        self.assertRegex(_file_diff(self.patch, f"{LIB}/Main.c"),
                         r"\+      UniXNUPickerBootLog \(PickerLogReason \(&Config, Index, TextMenu\)\);\n\+    \}\n\+\n"
                         r"     UniXNUBootGuardOnLaunch \(&Config, Index\);")
        self.assertIn('L"Entries started from this menu show their boot log"', main)
        ui = _added(self.patch, f"{LIB}/UiPicker.c")
        log = _function(ui + "\n", "UniXNUPickerBootLog")
        self.assertIn("mShowLog = Reason;", log)
        self.assertIn("mPickerTextMenu", log)
        self.assertRegex(ui, r"\nTextMenu:\n  PickerFreeBuffers \(\);\n  mPickerTextMenu = TRUE;\n")
        screen = _function(ui + "\n", "UniXNUPickerBootScreen")
        # The reason is used once, then cleared; it is checked before the console is swapped.
        self.assertRegex(screen, r"ShowLog  = mShowLog;\n  mShowLog = NULL;")
        self.assertLess(screen.index("if (ShowLog != NULL)"), screen.index("gST->ConOut  = &mSilentOut;"))

    def test_verbose_argument(self) -> None:
        # PickerVerbose() from the patch, built on the host: -v as a whole argument only.
        cc = self._cc()
        fn = _function(_added(self.patch, f"{LIB}/UiPicker.c") + "\n", "PickerVerbose")
        src = ("#include <stdint.h>\n#include <stdio.h>\n#include <stddef.h>\n"
               "typedef uint16_t CHAR16; typedef unsigned char BOOLEAN;\n#define CONST const\n#define STATIC static\n"
               "#define IN\n#define TRUE 1\n#define FALSE 0\n#define NULL_ARGS ((const CHAR16 *)0)\n"
               "static BOOLEAN PickerVerbose (const CHAR16 *Args);\n"
               "STATIC\nBOOLEAN" + fn + "\n"
               "int main (void) {\n"
               "  struct { const CHAR16 *a; int want; } v[] = {\n"
               "    { u\"-v\", 1 }, { u\"debug=0x14e -v\", 1 }, { u\"-v cpus=8\", 1 }, { u\"  -v  \", 1 },\n"
               "    { u\"a -v b\", 1 }, { u\"-vx\", 0 }, { u\"x-v\", 0 }, { u\"-V\", 0 }, { u\"vc-text=1\", 0 },\n"
               "    { u\"\", 0 }, { u\"-\", 0 }, { NULL_ARGS, 0 } };\n"
               "  int bad = 0;\n"
               "  for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) if (PickerVerbose (v[i].a) != v[i].want) { printf (\"case %zu\\n\", i); bad = 1; }\n"
               "  return bad;\n}\n")
        with tempfile.TemporaryDirectory() as tmp:
            c_file, exe = Path(tmp) / "verbose.c", Path(tmp) / "verbose"
            c_file.write_text(src.replace("NULL;", "0;"), encoding="utf-8")
            c = subprocess.run([cc, "-std=c11", "-Wall", "-Werror", "-Wno-unused-function", *SANITIZE, "-DNULL=((void *)0)",
                                str(c_file), "-o", str(exe)], capture_output=True, text=True, timeout=300)
            self.assertEqual(c.returncode, 0, c.stderr + src)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_templates(self) -> None:
        for path in TEMPLATES:
            data = tomllib.loads(path.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "-v"))
            reset = [e for e in data["entry"] if e.get("action") == "reset"]
            self.assertEqual([e["title"] for e in reset], ["Restart"], path)
            # The picker is added on the tablet by hand; the templates do not start it.
            self.assertFalse(any("Picker" in e.get("path", "") for e in data["entry"]), path)

    def test_applies_to_local_unixnu_checkout(self) -> None:
        if not (UNIXNU_DIR / LIB / "Config.c").is_file() or not shutil.which("git"):
            self.skipTest("work/UniXNU not checked out")
        # The picker builds on the reboot request patch. Mirror setup_build.sh
        # in a disposable tree for clean, partially patched and ready checkouts.
        with tempfile.TemporaryDirectory() as tmp:
            shutil.copytree(UNIXNU_DIR / "package", Path(tmp) / "package", symlinks=True)
            apply = ["git", "-C", tmp, "apply"]
            for patch in (FIRST, PATCH):
                rev = subprocess.run([*apply, "--reverse", "--check", str(patch)], capture_output=True, text=True)
                if rev.returncode:
                    result = subprocess.run([*apply, str(patch)], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
            # Setup detects installed patches by reverse-checking each independently.
            for patch in (FIRST, PATCH):
                rev = subprocess.run([*apply, "--reverse", "--check", str(patch)], capture_output=True, text=True)
                self.assertEqual(rev.returncode, 0, rev.stderr)

    def test_font_header_is_reproducible(self) -> None:
        regular, medium = FONT_DIR / "NotoSansSC-Regular.otf", FONT_DIR / "NotoSansSC-Medium.otf"
        if not regular.is_file() or not medium.is_file():
            self.skipTest("Noto Sans SC fonts not in work/fonts-noto")
        try:
            import PIL  # noqa: F401
        except ImportError:
            self.skipTest("no Pillow")
        import sys
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "PickerFont.h"
            r = subprocess.run([sys.executable, str(FONT_TOOL), "--regular", str(regular), "--medium", str(medium),
                                "--out", str(out)], capture_output=True, text=True, timeout=300)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(out.read_text(encoding="utf-8").rstrip("\n"),
                             _added(self.patch, f"{LIB}/PickerFont.h").rstrip("\n"))


if __name__ == "__main__":
    unittest.main()
