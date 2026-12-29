#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the UFS driver of the kernel, built from the patches (tests/ufs_driver_host_test.cpp).

bsd/dev/sm8845_ufs.c and bsd/dev/opd2515_ufs_queue.h exist only in the patches, so both can be put together without the XNU
sources. The kernel headers are empty files here and tests/ufs_sim_kernel.h takes their place. The simulation supplies
the register accesses, barriers and cache maintenance. Diagnostic formats use the host's uint64_t type.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XNU_DIR = ROOT / "board/opd2515/patches/xnu"
PACKAGE = ROOT / "board/opd2515/package"
SOURCES = ("bsd/dev/sm8845_ufs.c", "bsd/dev/opd2515_ufs_queue.h")
ASM = (
    ('__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (a) : "memory");', "v = sim_rd32(a);"),
    ('__asm__ volatile ("str %w0, [%1]" : : "r" (v), "r" (a) : "memory");', "sim_wr32(a, v);"),
    ('__asm__ volatile ("dsb sy" ::: "memory");', "__sync_synchronize();"),
    ('__asm__ volatile ("dc civac, %0" : : "r" (p) : "memory");', "(void)p;"),
    ('__asm__ volatile ("yield" ::: "memory");', "sched_yield();"),
    ('__asm__ volatile ("isb" ::: "memory");', "sched_yield();"),
    ('__builtin_arm_rsr64("CTR_EL0")', "0x40000ull"),
)


def host_diagnostics(text: str) -> str:
    # LP64 hosts can define uint64_t as unsigned long. ULL operands also promote the result to unsigned long long.
    # Accept a diagnostic's opening line and adjacent string literals only.
    continuation = False
    for line in text.splitlines():
        token = line.lstrip()
        diagnostic = token.startswith(("ufs_log(", "sm8845_usbcon_printf(", "printf(", "snprintf("))
        diagnostic = diagnostic or (continuation and token.startswith('"'))
        if not diagnostic and ("%llu" in line or "%#llx" in line):
            raise AssertionError("unexpected 64-bit format outside UFS diagnostics")
        continuation = diagnostic and ";" not in token
    # Count the exact substitutions so that new uses require checking their argument types and scope.
    for old, new, count in (
        ('%llu', '%" PRIu64 "', 50),
        ('%#llx', '%#" PRIx64 "', 3),
        ("(now_us() - t0) / 1000ULL, lost,", "(now_us() - t0) / UINT64_C(1000), lost,", 1),
        ("total_ops, dt_us / 1000ULL, iops,", "total_ops, dt_us / UINT64_C(1000), iops,", 1),
        ("g_data_win_first, g_data_win_last - 1ULL, blocks,", "g_data_win_first, g_data_win_last - UINT64_C(1), blocks,", 1),
        ("seconds, g_esp_win_first, g_esp_win_last - 1ULL);", "seconds, g_esp_win_first, g_esp_win_last - UINT64_C(1));", 2),
        ("extern void sm8845_usbcon_printf(const char *fmt, ...);",
         "extern void sm8845_usbcon_printf(const char *fmt, ...) __attribute__((__format__(__printf__, 1, 2)));", 1),
    ):
        if text.count(old) != count or (old.startswith("%") and "%" + old in text):
            raise AssertionError(f"check UFS diagnostic uses of {old!r}")
        text = text.replace(old, new)
    return "#include <inttypes.h>\n" + text


def driver_from_patches(out: Path) -> None:
    for line in (XNU_DIR / "series").read_text(encoding="utf-8").splitlines():
        name = line.strip()
        if not name or name.startswith("#"):
            continue
        text = (XNU_DIR / name).read_text(encoding="utf-8")
        parts = [
            m.group(0)
            for m in re.finditer(r"^--- \S+.*\n\+\+\+ (?:b/)?(\S+).*\n(?:[@+ \\-].*\n|\n)*?(?=^diff |^--- |\Z)", text, re.M)
            if m.group(1) in SOURCES
        ]
        if parts:
            res = subprocess.run(["patch", "-p1", "-s", "-d", str(out)], input="".join(parts), capture_output=True, text=True)
            if res.returncode != 0:
                raise AssertionError(f"{name}: {res.stdout}{res.stderr}")


class EspBlockDeviceTests(unittest.TestCase):
    def test_disk_arbitration_does_not_mount_the_esp_by_itself(self) -> None:
        # DiskArbitration reads autodiskmount from the IOMedia and its parents when the IOMedia appears, which happens
        # when the IOBlockStorageDriver matches the registered device; a value set after registerService() can come late.
        text = (PACKAGE / "Opd2515UfsBlockStorage.cpp").read_text(encoding="utf-8")
        start = re.search(r"^bool Opd2515EspBlockDevice::start\(IOService \*provider\)\n\{\n(.*?)^\}\n", text, re.S | re.M)
        self.assertIsNotNone(start)
        body = start.group(1)
        prop = body.find('setProperty("autodiskmount", kOSBooleanFalse);')
        self.assertGreaterEqual(prop, 0)
        self.assertEqual(body.count("registerService()"), 1)
        self.assertLess(prop, body.find("registerService()"))
        # A Content Hint on the device does not reach the IOMedia, which IOBlockStorageDriver makes with its own.
        self.assertNotIn('"Content Hint"', text)


class UfsDriverTests(unittest.TestCase):
    def test_driver_against_simulated_controller(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertTrue(cc and cxx, "no C or C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            driver_from_patches(tmp)
            source = tmp / SOURCES[0]
            text = source.read_text(encoding="utf-8")
            for old, new in ASM:
                self.assertIn(old, text)
                text = text.replace(old, new)
            self.assertNotIn("__asm__", text)
            for header in re.findall(r"#include <([^>]+)>", text):
                (tmp / "empty" / header).parent.mkdir(parents=True, exist_ok=True)
                (tmp / "empty" / header).write_text("", encoding="utf-8")
            # Add the real <inttypes.h> after collecting the empty kernel headers.
            source.write_text(host_diagnostics(text), encoding="utf-8")
            flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(ROOT / "tests"), "-I", str(PACKAGE)]
            steps = [
                [cc, "-std=gnu11", *flags, "-Wno-unused-function", "-I", str(tmp / "empty"), "-include", "ufs_sim_kernel.h",
                 "-c", str(source), "-o", str(tmp / "driver.o")],
                [cxx, "-std=c++17", *flags, str(ROOT / "tests/ufs_driver_host_test.cpp"), str(tmp / "driver.o"), "-pthread",
                 "-o", str(tmp / "ufs_driver_host_test")],
            ]
            for step in steps:
                built = subprocess.run(step, capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([str(tmp / "ufs_driver_host_test")], capture_output=True, text=True, timeout=600)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            print(run.stdout.strip(), file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
