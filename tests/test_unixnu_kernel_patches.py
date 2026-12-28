#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline L0/L1 regression checks for OPD2515 UniXNU kernel & submodule patches.

Validates:
  1. board/opd2515/patches/xnu/series integrity (no missing, orphaned, duplicate,
     or out-of-order patches; every patch contains valid unified-diff headers).
  2. Safety invariants for critical kernel patches (0023..0029) and exclusion of
     known-conflicting upstream patches (e.g. macos-owner-volume-group alongside
     0022, or macos-gpu-bundle-stale-dylib-cleanup alongside Turnip).
  3. Submodule patch directories (unixnu, darwinboot, xnuprelink, ramblock,
     armsmmu4k) are non-empty, valid unified diffs, and wired into setup_build.sh.
  4. board.toml retains required safety settings (gpu_backend stays m2v/Turnip;
     no accidental sleep-disabled/rosv regression).
  5. When work/UniXNU is checked out locally:
     - NativeRamBlock.cpp preserves all inline-patch anchors used
       by build-opd2515-drivers.py (and leaves zero unpatched IOMallocZero(4096)).
     - XnuPrelink Python unit tests (test_*.py) pass.
     - setup_build.sh passes `bash -n`.
"""
from __future__ import annotations

import os
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest import mock

RELEASE_ROOT = Path(__file__).resolve().parents[1]
BOARD_DIR = RELEASE_ROOT / "board" / "opd2515"
PATCHES_DIR = BOARD_DIR / "patches"
XNU_DIR = PATCHES_DIR / "xnu"
SERIES_FILE = XNU_DIR / "series"
SETUP_SH = RELEASE_ROOT / "scripts" / "setup_build.sh"
BUILD_DRIVERS_PY = BOARD_DIR / "scripts" / "build-opd2515-drivers.py"
UNIXNU_DIR = RELEASE_ROOT / "work" / "UniXNU"


def _parse_series(path: Path) -> list[str]:
    entries: list[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line)
    return entries


def _is_valid_unified_diff(path: Path) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    return bool(re.search(r"^---\s+\S+", text, re.M) and re.search(r"^\+\+\+\s+\S+", text, re.M))


def _patch_hunks(name: str) -> list[tuple[str, str]]:
    """The (before, after) text of every hunk of an XNU patch."""
    hunks: list[tuple[str, str]] = []
    text = (XNU_DIR / name).read_text(encoding="utf-8")
    for part in re.split(r"^@@ .*\n", text, flags=re.M)[1:]:
        lines = re.split(r"^(?:diff --git|--- a/)", part, maxsplit=1, flags=re.M)[0].splitlines()
        hunks.append((
            "".join(line[1:] + "\n" for line in lines if line[:1] in (" ", "-")),
            "".join(line[1:] + "\n" for line in lines if line[:1] in (" ", "+")),
        ))
    return hunks


_UNIXNU_HOST_BASE_H = (
    "#include <stddef.h>\n#include <stdint.h>\ntypedef unsigned char BOOLEAN;\ntypedef uint8_t UINT8;\n"
    "typedef uint32_t UINT32;\ntypedef uint64_t UINT64;\ntypedef uintptr_t UINTN;\ntypedef intptr_t INTN;\n"
    "#define VOID void\n#define IN\n#define OUT\n#define STATIC static\n#define TRUE ((BOOLEAN)1)\n#define FALSE ((BOOLEAN)0)\n"
)


def _series_source(dest: Path, source_path: str) -> str:
    """source_path as the XNU series leaves it, built up in dest from the patches that touch it."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env["GIT_CEILING_DIRECTORIES"] = str(dest.parent)
    for name in _parse_series(SERIES_FILE):
        if f"+++ b/{source_path}" not in (XNU_DIR / name).read_text(encoding="utf-8"):
            continue
        res = subprocess.run(
            ["git", "apply", f"--include={source_path}", str(XNU_DIR / name)],
            cwd=dest, env=env, capture_output=True, text=True, timeout=30,
        )
        if res.returncode != 0:
            raise AssertionError(f"{name}: {res.stderr}")
    return (dest / source_path).read_text(encoding="utf-8")


class UniXnuKernelPatchTests(unittest.TestCase):
    def test_xnu_series_matches_disk_and_is_ordered(self) -> None:
        self.assertTrue(SERIES_FILE.is_file(), f"Missing {SERIES_FILE}")
        entries = _parse_series(SERIES_FILE)
        self.assertGreater(len(entries), 10, "XNU patch series unexpectedly short")
        self.assertEqual(len(entries), len(set(entries)), "Duplicate entries in XNU patch series")

        on_disk = sorted(p.name for p in XNU_DIR.glob("*.patch"))
        self.assertEqual(sorted(entries), on_disk, "Mismatch between series file and *.patch files on disk")

        # Monotonic 4-digit numeric prefix ordering
        nums = []
        for name in entries:
            m = re.match(r"^(\d{4})-", name)
            self.assertIsNotNone(m, f"Patch missing 4-digit prefix: {name}")
            nums.append(int(m.group(1)))
            self.assertTrue(_is_valid_unified_diff(XNU_DIR / name), f"Invalid unified diff: {name}")
        self.assertEqual(nums, sorted(nums), f"XNU patch series out of numeric order: {nums}")

    def test_no_conflicting_upstream_patches(self) -> None:
        entries = _parse_series(SERIES_FILE)
        joined = "\n".join(entries)
        forbidden = [
            "macos-owner-volume-group",          # conflicts with 0022-opd2515-system-data-flag-and-bindfs-root-name
            "macos-gpu-bundle-stale-dylib",      # deletes libvulkan_freedreno.dylib needed by Adreno 829 Turnip
            "native-wifi-association-event",     # duplicates 0012-wifi-kev-cluster-mbuf
            "macos-dyld-16k-image-alignment",    # 16 KiB user maps (0074) already align the images
        ]
        for bad in forbidden:
            self.assertNotIn(bad, joined, f"Conflicting upstream patch must not be added to series: {bad}")

    def test_critical_patch_invariants(self) -> None:
        entries = set(_parse_series(SERIES_FILE))
        required = {
            "0022-opd2515-system-data-flag-and-bindfs-root-name.patch": [
                "vfs_setmntsystemdata",
                "VOL_CAP_FMT_VOL_GROUPS",
            ],
            "0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch": [
                "UPL_HAS_NEEDED",
                "ml_timebase_user_fixup",
            ],
            "0024-upstream-native-ktrace-bg-policy.patch": [
                "ktrace-bg",
                "native_ktrace_bg_allowed",
            ],
            "0025-upstream-arm64-connectivity-tg-isolation.patch": [
                "THREAD_GROUP_FLAGS_STRICT_TIMERS",
                "splsched",
                "native_task_isolate_thread_group",
            ],
            "0026-upstream-native-non-cprotect-compat.patch": [
                "MNT_CPROTECT",
                "*retval = 4;",
            ],
            "0027-upstream-bindfs-stable-fsid-uuid-and-ls-store-persist.patch": [
                "bindfs_stable_boot_fsid",
                "ATTR_VOL_UUID",
            ],
            "0028-upstream-macos-jetsam-swap-policy.patch": [
                "swap_high_pct",
                "XNU_TARGET_OS_OSX",
                "vm: macOS proactive swap watermark",
            ],
            "0029-upstream-macos-gpu-bundles-sandbox-map.patch": [
                "gpu-bundle-mmap",
                "gpu-addon",
                "/Library/GPUBundles",
            ],
            "0030-opd2515-rosv-shared-space-and-iokit-volgroup.patch": [
                "native_union_apply_data_space",
                "native_union_get_paired_bsd_names",
                "native_rosv_copy_property",
                "native_rosv_wrap_child_iterator",
                "native_rosv_volgroup_excluded_proc",
                "native_owner_macos_materialize_library_apple",
            ],
            "0033-opd2515-arm64-amp-edge-scheduler.patch": [
                "#define __ARM_AMP__",
                "opd2515_amp_mode",
                "opd2515_amp_ready",
                "opd2515_cluster_qos_mask",
                "opd2515_sched_get_amp_status",
            ],
            "0034-opd2515-ufs-ddr-qos-guard.patch": [
                "sm8845_ufs_get_io_ops",
                "sm8845_ufs_get_inflight",
                "sm8845_ufs_set_io_boost_hook",
                "g_ufs_read_active",
            ],
            "0035-opd2515-builtin-boot-args.patch": [
                "extern char PE_builtin_boot_args[];",
                "PE_parse_boot_argn_internal(PE_builtin_boot_args",
            ],
            "0036-opd2515-reboot-android-0x3e-and-bootguard.patch": [
                "REBOOT_REASON_ANDROID",
                "0x3eu",
                "reboot android",
                "sm8845_usbcon_psci_reset",
            ],
            "0044-opd2515-ufs-hibern8.patch": [
                "sm8845_ufs_hibern8",
                "sm8845_ufs_auto_hibern8_set",
                "sm8845_ufs_auto_hibern8_hold",
                "ah8_disarm",
            ],
            "0037-opd2515-ufs-esp-write-window.patch": [
                "opd_ufs_is_gpt_basic_data_guid",
                "opd_ufs_validate_fat32_bpb",
                "opd_ufs_validate_esp_geometry",
                "sm8845_ufs_esp_get_info",
                "sm8845_ufs_esp_set_lease",
                "sm8845_ufs_esp_write_blocks",
                "OPD_UFS_ESP_MAX_LEASE_S",
            ],
            "0047-opd2515-ufs-write-faults.patch": [
                "opd_ufs_retry_next",
                "opd_ufs_q_can_alloc",
                "OPD_UFS_READ_TIMEOUT_US",
                "OPD_UFS_WRITE_TIMEOUT_US",
                "OPD_UFS_SYNC_TIMEOUT_US",
                "opd_ufs_q_count_stall",
                "ufs_note_cache_loss",
                "ufs_wait_answers",
                "sm8845_ufs_failure_text",
                "sm8845_ufs_get_io_stats",
                "sm8845_ufs_inject_busy",
            ],
            "0066-opd2515-ufs-host-reset.patch": [
                "ufs_recover",
                "\"ufs-reset\"",
                "opd_ufs_reset_permitted",
                "opd_ufs_q_reset_end",
                "opd_ufs_is_reset_ua",
                "ufs_note_cache_loss(&c, &r);",
                "ufs_cache_refuses",
                "g_esp_losses_old",
                "timeout_us >= OPD_UFS_READ_TIMEOUT_US && ufs_can_reset()",
                "sm8845_ufs_inject_reset",
            ],
            "0067-opd2515-ufs-parallel-commands.patch": [
                "opd_ufs_pipe_run",
                "\"ufs-read-pipe\"",
                "\"ufs-write-pipe\"",
                "sm8845_ufs_read_runs",
                "sm8845_ufs_write_runs",
                "ufs_read_begin",
            ],
            "0068-opd2515-ufs-spin-without-lock.patch": [
                "static uint32_t g_spin_us;",
                "while (!__atomic_load_n(&g_q.resetting, __ATOMIC_ACQUIRE) && !g_dead)",
                "const bool spun = !piped && ufs_spin(c, slot, t0);",
            ],
            "0040-opd2515-necp-standalone-signing-identifier.patch": [
                "NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER",
                "kernel_policy->cond_signing_identifier != NULL",
                "cs_identity_get",
            ],
            "0041-opd2515-vmm-hide-1024-and-space-escape.patch": [
                "static char vmm_hide[1024];",
                "item[i] == '+' && pname[i] == ' '",
                "__builtin_arm_yield()",
            ],
            "0042-opd2515-hide-zero-cpu-frequency-sysctls.patch": [
                "sysctl_cpu_frequency",
                "OPD2515",
                "#if 0",
                "ENOENT",
            ],
            "0048-opd2515-osproductversion-cap-proc-filter.patch": [
                "opd2515_osver_cap.h",
                "opd2515_osver_cap_resolve",
                "opd2515_osver_cap_hits",
                "osver-cap",
                "26C5035r",
                "27.2",
                "__builtin_arm_yield()",
            ],
            "0051-opd2515-simulator-runtime.patch": [
                'TUNABLE(uint32_t, opd2515_simrt, "simrt", 0);',
                'native_cryptexd_ready && strcmp(path, "/usr/libexec/cryptexd") == 0',
                "/private/var/ngpu/preboot/com.apple.security.cryptexd/Cryptexes/",
                "vnop_ioctl_desc",
                "cnp->cn_nameiop == CREATE && (cnp->cn_flags & WILLBEDIR)",
            ],
            "0055-opd2515-no-scaled-gear-images.patch": [
                "+#define PEXPERT_NO_2X_IMAGES 1",
                "+#define PEXPERT_NO_3X_IMAGES 1",
            ],
            "0056-opd2515-no-vm-parameter-validation-test.patch": [
                "-osfmk/tests/vm_parameter_validation_kern.c",
                "-bsd/tests/vm_parameter_validation_kern_bsd.c",
            ],
            "0046-opd2515-cs-bitmap-skip-text-fixup-pages.patch": [
                "cs_text_fixup_page_targeted",
                "cs_timebase_page_has_fixup",
                "fixup_skip_bitmap",
                "CS_BITMAP_CHECK",
                "CS_BITMAP_SET",
            ],
        }
        for name, needles in required.items():
            self.assertIn(name, entries, f"Required patch missing from series: {name}")
            text = (XNU_DIR / name).read_text(encoding="utf-8")
            for needle in needles:
                self.assertIn(needle, text, f"Expected invariant {needle!r} missing in {name}")
        # SM8845 Aff1=0..5/Aff2=0..1 MUST NOT define HAS_CLUSTER (breaks phys_cluster_id assert).
        amp_patch = (XNU_DIR / "0033-opd2515-arm64-amp-edge-scheduler.patch").read_text(encoding="utf-8")
        self.assertNotIn("#define HAS_CLUSTER", amp_patch, "0033 must never define HAS_CLUSTER on SM8845")
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn('"armcpu-edge=1"', board_toml, "board.toml must pass armcpu-edge=1 for sched_edge_cpu_init_completed")

    def test_ufs_queue_header_matches_the_kernel_copy(self) -> None:
        # The kernel gets the queue header from the patches, the host tests and the drivers from the package.
        name = "bsd/dev/opd2515_ufs_queue.h"
        with tempfile.TemporaryDirectory() as td:
            for entry in _parse_series(SERIES_FILE):
                text = (XNU_DIR / entry).read_text(encoding="utf-8")
                m = re.search(
                    rf"^--- (?:a/{re.escape(name)}|/dev/null)\n\+\+\+ b/{re.escape(name)}\n(?:[@+ \\-].*\n|\n)*?(?=^diff |^--- |\Z)",
                    text, re.M,
                )
                if m is None:
                    continue
                res = subprocess.run(["patch", "-p1", "-s", "-d", td], input=m.group(0), capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, f"{entry}: {res.stdout}{res.stderr}")
            built = (Path(td) / name).read_text(encoding="utf-8")
        self.assertEqual(built, (BOARD_DIR / "package" / "Opd2515UfsQueue.h").read_text(encoding="utf-8"))

    def test_upstream_p0_patches_do_not_overlap_each_other(self) -> None:
        touched: dict[str, list[str]] = {}
        for p in sorted(XNU_DIR.glob("002[4-9]-*.patch")):
            for m in re.finditer(r"^\+\+\+ b/(.+)$", p.read_text(encoding="utf-8"), re.M):
                touched.setdefault(m.group(1), []).append(p.name)
        overlaps = {f: ps for f, ps in touched.items() if len(ps) > 1}
        self.assertEqual(overlaps, {}, f"Unexpected file overlaps among 0024..0029: {overlaps}")

    def test_unixnu_fork_wired_into_setup_build(self) -> None:
        self.assertTrue(SETUP_SH.is_file(), f"Missing {SETUP_SH}")
        setup_text = SETUP_SH.read_text(encoding="utf-8")
        self.assertIn('UNIXNU_URL="https://github.com/GuangYiDing/UniXNU.git"', setup_text)
        self.assertIn('UNIXNU_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'UNIXNU_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn('GBL_URL="https://github.com/GuangYiDing/gbl_root_canoe.git"', setup_text)
        self.assertIn('GBL_BRANCH="opd2515"', setup_text)
        self.assertRegex(setup_text, r'GBL_COMMIT="[0-9a-f]{7,40}"')
        self.assertIn("submodule sync --recursive", setup_text)
        self.assertIn("submodule update --init --recursive", setup_text)

        # Migrated patch directories must not linger to avoid dual-source drift.
        for migrated in ("unixnu", "darwinboot", "xnuprelink", "ramblock", "armsmmu4k", "adrenometal", "efisp"):
            self.assertFalse(
                (PATCHES_DIR / migrated).exists(),
                f"Stale migrated patch dir still exists: {PATCHES_DIR / migrated}",
            )

        gitmodules = UNIXNU_DIR / ".gitmodules"
        if gitmodules.is_file():
            gm_text = gitmodules.read_text(encoding="utf-8")
            for sub, name in (
                ("drivers/DarwinBoot", "DarwinBoot"),
                ("drivers/RamBlock", "RamBlock"),
                ("kits/ArmSmmu4K", "ArmSmmu4K"),
                ("kits/XnuPrelink", "XnuPrelink"),
                ("drivers/AdrenoMetal", "AdrenoMetal"),
            ):
                self.assertIn(
                    f"url = https://github.com/GuangYiDing/{name}.git",
                    gm_text,
                    f".gitmodules missing GuangYiDing fork URL for {sub}",
                )

        res = subprocess.run(["bash", "-n", str(SETUP_SH)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, f"setup_build.sh syntax error: {res.stderr}")

    def test_ramblock_inline_patch_anchors_match(self) -> None:
        rb_cpp = UNIXNU_DIR / "drivers" / "RamBlock" / "NativeRamBlock.cpp"
        if not rb_cpp.is_file():
            self.skipTest("work/UniXNU/drivers/RamBlock not checked out")
        rb = rb_cpp.read_text(encoding="utf-8")
        anchors = [
            '#include "SparseDisk.h"',
            '  SeedDisk big = {};',
            '              if (!self->sparse.pages[i]) {\n                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));',
            '    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;',
            '  if(sparse.pages||isBig){\n    struct Operations {\n      IOMemoryDescriptor *buffer;\n      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}\n      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}\n      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}\n    } ops={buffer};',
            '    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);',
            '    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);\n    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};',
        ]
        for idx, anchor in enumerate(anchors):
            self.assertIn(anchor, rb, f"NativeRamBlock.cpp missing build-opd2515-drivers.py anchor #{idx}")
            rb = rb.replace(anchor, "/*PATCHED*/", 1)
        for anchor in (
            'volatile uint32_t native_data_write_back = 0;\n',
            '  struct StoreOps {\n    bool cached = false;\n',
            '    bool sync() { return native_ufs_store_sync(); }\n  };\n',
            '      if (!ok) {\n        __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);\n',
            '    if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);\n',
            '  *waited += mach_absolute_time() - t0;\n',
            '      IOLockLock(disk->bitLock);\n      const bool ok = disk->overlay.commitRun(store, index, count);\n',
        ):
            self.assertIn(anchor, rb, "NativeRamBlock.cpp missing a write-latch anchor of build-opd2515-drivers.py")
        self.assertNotIn("IOMallocZero(4096)", rb, "Unpatched IOMallocZero(4096) remains in NativeRamBlock.cpp")

    def test_xnuprelink_unit_tests_pass(self) -> None:
        xp_dir = UNIXNU_DIR / "kits" / "XnuPrelink"
        if not xp_dir.is_dir():
            self.skipTest("work/UniXNU/kits/XnuPrelink not checked out")
        env = dict(os.environ)
        env.pop("SDKROOT", None)
        res = subprocess.run(
            [sys.executable, "-m", "unittest", "discover", "-s", str(xp_dir), "-p", "test_*.py"],
            cwd=str(xp_dir),
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(res.returncode, 0, f"XnuPrelink unit tests failed:\n{res.stdout}\n{res.stderr}")

    def test_apple_id_vmm_hide_and_identity_contracts(self) -> None:
        # 1. PE_builtin_boot_args in KeyStoreProbe.cpp: strong symbol, required Apple ID + Continuity daemons,
        #    and vmm-hide value strictly within 0041's 1023-byte buffer cap (with AMFI/WindowServer/watchdogd excluded).
        ks = (BOARD_DIR / "package" / "KeyStoreProbe.cpp").read_text(encoding="utf-8")
        m = re.search(
            r'char\s+PE_builtin_boot_args\s*\[\s*\]\s*=\s*((?:"[^"]*"\s*)+);',
            ks,
        )
        self.assertIsNotNone(m, "KeyStoreProbe.cpp missing strong PE_builtin_boot_args[] definition")
        self.assertNotIn("__attribute__((weak))", ks, "Kernel drivers must not define weak symbols")
        builtin_val = "".join(re.findall(r'"([^"]*)"', m.group(1)))
        vm = re.search(r'(?:^|\s)vmm-hide=(\S+)', builtin_val)
        self.assertIsNotNone(vm, f"PE_builtin_boot_args missing vmm-hide=...: {builtin_val!r}")
        vmm_hide = vm.group(1)
        self.assertLessEqual(
            len(vmm_hide), 1023,
            f"vmm-hide value exceeds 0041 1023-byte truncation cap ({len(vmm_hide)} bytes)",
        )
        procs = set(vmm_hide.split(","))
        for req in (
            "adid", "fairplayd", "fairplaydeviceidentityd", "akd", "apsd", "bluetoothd",
            "useractivityd", "UniversalControl", "AirPlay+Receiver",
            "ContinuityCaptureAgent", "SidecarRelay", "SidecarDisplayAgent",
            "avconferenced", "callservicesd", "chronod", "iPhone+Mirroring",
        ):
            self.assertIn(req, procs, f"vmm-hide missing required daemon {req!r}")
        for forbidden in ("amfid", "WindowServer", "watchdogd"):
            self.assertNotIn(forbidden, procs, f"vmm-hide must never hide {forbidden!r}")
        for tok in procs:
            self.assertLessEqual(len(tok), 31, f"vmm-hide token exceeds 31-char proc_best_name limit: {tok!r}")

        oc = re.search(r'(?:^|\s)osver-cap=(\S+)', builtin_val)
        self.assertIsNotNone(oc, f"PE_builtin_boot_args missing osver-cap=...: {builtin_val!r}")
        osver_cap = oc.group(1)
        self.assertLessEqual(
            len(osver_cap), 1023,
            f"osver-cap value exceeds 0048 1023-byte truncation cap ({len(osver_cap)} bytes)",
        )
        cap_procs = set(osver_cap.split(","))
        for req in ("Skydive", "SkydiveHelper", "SkyComputerUseService", "SkyComputerUseClient", "CUALockScreenGuardian"):
            self.assertIn(req, cap_procs, f"osver-cap missing required process {req!r}")
        for forbidden in ("launchd", "WindowServer", "amfid", "watchdogd", "ChatGPT"):
            self.assertNotIn(forbidden, cap_procs, f"osver-cap must not cap {forbidden!r}")
        for tok in cap_procs:
            self.assertLessEqual(len(tok), 31, f"osver-cap token exceeds 31-char proc_best_name limit: {tok!r}")
        self.assertNotIn("Skydive", procs, "vmm-hide must never hide Skydive (breaks ParavirtualizedVideoEncoder)")

        # 1b. VideoToolbox LowLatencyRateControl three-gate contract:
        #     Gate 1: VtHost advertises Apple AVE encoder IDs (VideoProcessing whitelist);
        #     Gate 2: Opd2515VideoProbe publishes exact 14-char "arm-io,vmapple" (NOT "arm-io,vmapple1")
        #             on IODeviceTree:/arm-io for VCPRealtimeEncoder passthrough.
        vt_wire = (BOARD_DIR / "package" / "qcom_iris" / "kernel" / "VtWire.h").read_text(encoding="utf-8")
        vt_host = (BOARD_DIR / "package" / "qcom_iris" / "kernel" / "VtHost.cpp").read_text(encoding="utf-8")
        vid_probe = (BOARD_DIR / "package" / "Opd2515VideoProbe.cpp").read_text(encoding="utf-8")
        self.assertIn("com.apple.videotoolbox.videoencoder.ave.avc", vt_wire)
        self.assertIn("com.apple.videotoolbox.videoencoder.ave.hevc", vt_wire)
        self.assertNotIn("com.unixnu.videoencoder.iris.avc", vt_host)
        self.assertNotIn("com.unixnu.videoencoder.iris.hevc", vt_host)
        self.assertIn('kArmIoVmappleCompat[15] = "arm-io,vmapple";', vt_wire)
        self.assertNotIn('"arm-io,vmapple1"', vid_probe)
        self.assertIn("kArmIoVmappleCompat", vid_probe)

        # 2. board.toml kernel_args stays well under DarwinBoot's 1023-byte CommandLine limit
        #    and carries the appstoreagent cross-container fixup.
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")
        self.assertIn("appstoreagent,6d3388,412a009021801f91,c12a009021803391", board_toml)
        ka_m = re.search(r'kernel_args\s*=\s*\[(.*?)\]', board_toml, re.S)
        self.assertIsNotNone(ka_m, "board.toml missing kernel_args array")
        args_list = re.findall(r'"([^"]+)"', ka_m.group(1))
        cmdline = " ".join(args_list)
        self.assertLess(
            len(cmdline), 1000,
            f"board.toml kernel_args too close to 1023-byte DarwinBoot cap ({len(cmdline)} bytes)",
        )

        # 3. Opd2515Ethernet prefers /chosen/mac-address-wifi0 and publishes IOPrimaryInterface on en0.
        eth = (BOARD_DIR / "package" / "Opd2515Ethernet.cpp").read_text(encoding="utf-8")
        self.assertIn('"mac-address-wifi0"', eth)
        self.assertIn('"IOPrimaryInterface"', eth)

        # 4. Opd2515BtService derives per-device Bluetooth MAC from /chosen/unique-chip-id.
        bt_svc = (BOARD_DIR / "package" / "Opd2515BtService.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2515_bt_default_mac", bt_svc)
        self.assertIn('"unique-chip-id"', bt_svc)

    def test_dualboot_ux_0x3e_scale4_and_boot_guard_contracts(self) -> None:
        # 1. Both unixnu.toml.template copies stay in sync and carry [ui] scale = 4 + Boot Guard.
        rel_tmpl = (RELEASE_ROOT / "releases" / "efi" / "unixnu.toml.template").read_text(encoding="utf-8")
        brd_tmpl = (BOARD_DIR / "configs" / "unixnu.toml.template").read_text(encoding="utf-8")
        self.assertEqual(rel_tmpl, brd_tmpl, "releases/efi and board/opd2515/configs unixnu.toml.template drifted")
        self.assertRegex(rel_tmpl, r"(?m)^\[ui\]\s*$")
        self.assertRegex(rel_tmpl, r"(?m)^scale\s*=\s*4\s*$")
        self.assertRegex(rel_tmpl, r'(?m)^fallback\s*=\s*"macos-stable"\s*$')
        self.assertRegex(rel_tmpl, r"(?m)^max_failures\s*=\s*2\s*$")

        # 2. gbl_root_canoe fork (opd2515 branch) supports both 0x3d (GBL Fastboot)
        #    and 0x3e (one-shot Normal Boot / Android) when checked out locally.
        gbl_dir = next(
            (
                cand
                for cand in (
                    RELEASE_ROOT / "work" / "gbl_root_canoe",
                    RELEASE_ROOT.parent / "work" / "gbl_root_canoe",
                )
                if (cand / "submodules" / "uefi" / "edk2" / "QcomModulePkg").is_dir()
            ),
            None,
        )
        if gbl_dir is not None:
            qcom_pkg = gbl_dir / "submodules" / "uefi" / "edk2" / "QcomModulePkg"
            gbl_src = "\n".join(
                (qcom_pkg / rel).read_text(encoding="utf-8")
                for rel in (
                    "Application/LinuxLoader/LinuxLoader.c",
                    "Application/LinuxLoader/SuperFbEntries.c",
                    "Application/LinuxLoader/SuperFbMenu.h",
                    "Library/FastbootLib/FastbootCmds.c",
                    "Library/FastbootLib/FastbootMain.c",
                )
            )
            for needle in (
                "ResetReason == 0x3d",
                "ResetReason == 0x3e",
                "SfbLaunchNormalBootEntry",
                "ABL_normal.efi",
                "SfbLaunchEntry (&Menu.Entry[Match], TRUE, FALSE)",
                "0x3d,0x3e-74ed59f",
            ):
                self.assertIn(needle, gbl_src, f"gbl_root_canoe fork missing {needle!r}")

        # 3. prepare_esp_upgrade.ensure_ui_scale injects or updates [ui] scale cleanly.
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu
        sample_no_ui = 'version = 1\n\n[boot]\ntimeout = 3\n\n[kits]\nautoload = false\n'
        patched, changed = peu.ensure_ui_scale(sample_no_ui, 4)
        self.assertTrue(changed)
        self.assertIn("[ui]\nscale = 4\n", patched)
        patched2, changed2 = peu.ensure_ui_scale(patched, 4)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)
        bg_patched, bg_changed = peu.ensure_boot_guard(patched2)
        self.assertTrue(bg_changed)
        self.assertIn('fallback = "macos-stable"\n', bg_patched)
        self.assertIn("max_failures = 2\n", bg_patched)
        bg_patched2, bg_changed2 = peu.ensure_boot_guard(bg_patched)
        self.assertFalse(bg_changed2)
        self.assertEqual(bg_patched2, bg_patched)

    def test_esp_upgrade_rejects_data_reset_args(self) -> None:
        with mock.patch.object(sys, "path", [str(RELEASE_ROOT / "scripts"), *sys.path]):
            import prepare_esp_upgrade as peu

        # RamBlock 9e5962d NativeRamBlock.cpp:269-272 discards the Data overlay for
        # 1 and 2. XNU pexpert/gen/bootargs.c also accepts bare keys and other radices.
        entry = '[[entry]]\ntype = "xnu"\nargs = "{}"\n'
        for arg in (
            "data-reset=1", "data-reset=2", "data-reset", "data-reset=01",
            "data-reset=0x2", "data-reset=0b1", "data-reset=1 data-reset=0",
            "data-reset=0 data-reset=2", r"data\u002dreset=1", r"-v\tdata-reset=2",
        ):
            with self.subTest(arg=arg), self.assertRaises(ValueError):
                peu.parse_xnu_args(entry.format(f"-v\t{arg} debug=0"))

        # Only the selected XNU args are staged. An install menu can have its
        # own confirmation arguments, and unrelated keys/values must survive.
        safe = "-v  data-reset=0 my-data-reset=1 data-reset-log=2 other=data-reset=1"
        menu = entry.format(safe) + '[[entry]]\nid = "install"\nconfirm_args = ["data-reset=1"]\n'
        self.assertEqual(peu.parse_xnu_args(menu), safe)

    def test_reboot_android_request_matches_unixnu_same_source(self) -> None:
        """kern.opd2515_reboot_gbl=2 and serial `reboot android` leave exactly the byte UniXNU takes as a request.

        reboot_with_sdam_reason() as the series leaves it runs against a model of sdam@7148; the byte it writes is
        decoded by RebootRequest.c from board/opd2515/unixnu-patches. GBL (0x3d) and ABL (0x02) stay foreign to UniXNU.
        """
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the same-source reboot test")

        source_path = "bsd/dev/sm8845_usbcon.c"
        unixnu_patch = BOARD_DIR / "unixnu-patches" / "0001-boot-one-shot-restart-to-android.patch"
        lib = "package/UniXNUPkg/Library/UniXNULib"
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(tmp_dir.parent)
            source = _series_source(tmp_dir, source_path)
            for name in ("RebootRequest.c", "RebootRequest.h"):
                res = subprocess.run(
                    ["git", "apply", f"--include={lib}/{name}", str(unixnu_patch)],
                    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(res.returncode, 0, f"{unixnu_patch.name}: {res.stderr}")

            # Every way macOS asks for Android ends in reboot_with_sdam_reason(REBOOT_REASON_ANDROID, ...).
            self.assertIn('strcmp(u.mon, "reboot android") == 0) {\n\t\tu.mon_cmd = 13;', source)
            self.assertIn('} else if (c == 13) {\n\t\treboot_with_sdam_reason(REBOOT_REASON_ANDROID, "android");', source)
            self.assertIn("(c == 4 || c == 9 || c == 11 || c == 12 || c == 13)", source)
            handler = source[source.index("\nsysctl_opd2515_reboot_gbl SYSCTL_HANDLER_ARGS"):]
            handler = handler[:handler.index("\nSYSCTL_PROC(_kern, OID_AUTO, opd2515_reboot_gbl,")]
            self.assertIn("usbcon_leaving_hook();", handler)
            android_then_reset = re.compile(
                r'reboot_with_sdam_reason\(REBOOT_REASON_ANDROID, "android"\);\n\t+\}\n(?:\t+note\([^;]*;\n\t+flush_tx_before_reset\(\);\n)?\t+psci_system_reset\(\);'
            )
            self.assertEqual(len(android_then_reset.findall(handler)), 1)
            thread = source[source.index("\nusbcon_thread(__unused void *arg"):]
            self.assertEqual(len(android_then_reset.findall(thread)), 2)

            defines = "\n".join(re.findall(r"^#define (?:SDAM_REG_|REBOOT_REASON_)\w+\s+0x[0-9a-f]+u", source, re.M))
            func = source[source.index("static void\nreboot_with_sdam_reason("):]
            func = func[:func.index("\n}\n") + 3]
            harness = r"""
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
@DEFINES@
static struct { bool sdam_probed, sdam_wr_ok, busy_wait; int sdam_apid; uintptr_t sdam_obs, sdam_chn; } u;
static uint8_t regs[256];
static int writes, resets, failed;
static void sdam71_probe_ro(void) { u.sdam_probed = true; }
static int sdam71_obs_rd8(uint8_t reg, uint8_t *val, uint32_t *st) { *st = 1u; *val = regs[reg]; return 0; }
static int sdam71_chn_wr8(uint8_t reg, uint8_t val, uint32_t *st) {
    *st = 1u;
    if (reg != SDAM_REG_RESTART_REASON) return -1;
    regs[reg] = val; writes++; return 0;
}
static void note(const char *fmt, ...) { (void)fmt; }
static void flush_tx_before_reset(void) {}
static void psci_system_reset(void) { resets++; }
@FUNC@
#include "RebootRequest.c"
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failed = 1; } } while (0)
static void reboot(uint8_t reason, uint8_t old, bool wr_ok) {
    u.sdam_probed = true; u.sdam_wr_ok = wr_ok; u.sdam_apid = 583; u.sdam_obs = 1; u.sdam_chn = 1;
    regs[SDAM_REG_MEM_SIZE] = 0x04; regs[SDAM_REG_RESTART_REASON] = old; writes = 0; resets = 0;
    reboot_with_sdam_reason(reason, "test");
}
int main(void) {
    const uint8_t olds[] = { 0x00, 0x01, 0x7a, 0x7d, 0xfe, 0xff };
    for (unsigned i = 0; i < sizeof(olds); i++) {
        uint8_t old = olds[i];
        reboot(REBOOT_REASON_ANDROID, old, true);
        uint8_t r = regs[SDAM_REG_RESTART_REASON];
        CHECK(writes == 1 && resets == 1);
        CHECK(r == (uint8_t)((old & 1u) | 0x7cu));
        CHECK(UniXNURebootRequestIsAndroid(r));
        CHECK(UniXNURebootRequestClearValue(r) == (old & 1u));
        reboot(REBOOT_REASON_GBL, old, true);
        CHECK(!UniXNURebootRequestIsAndroid(regs[SDAM_REG_RESTART_REASON]));
        reboot(REBOOT_REASON_BOOTLOADER, old, true);
        CHECK(!UniXNURebootRequestIsAndroid(regs[SDAM_REG_RESTART_REASON]));
    }
    CHECK(UNIXNU_RR_SDAM_REG == SDAM_REG_RESTART_REASON);
    CHECK(UNIXNU_RR_REASON_ANDROID == REBOOT_REASON_ANDROID);
    /* No write channel: nothing is written and the serial command does not reset. */
    reboot(REBOOT_REASON_ANDROID, 0x00, false);
    CHECK(writes == 0 && resets == 0 && regs[SDAM_REG_RESTART_REASON] == 0x00);
    /* An implausible SDAM size: nothing is written. */
    u.sdam_wr_ok = true; regs[SDAM_REG_MEM_SIZE] = 0x00; writes = 0; resets = 0;
    reboot_with_sdam_reason(REBOOT_REASON_ANDROID, "test");
    CHECK(writes == 0 && resets == 0);
    return failed;
}
""".replace("@DEFINES@", defines).replace("@FUNC@", func)
            (tmp_dir / lib / "Base.h").write_text(_UNIXNU_HOST_BASE_H, encoding="utf-8")
            c_file = tmp_dir / "reboot_android.c"
            bin_file = tmp_dir / "reboot_android"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(tmp_dir / lib),
                 str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_restart_reason_write_matches_kernel_encoding(self) -> None:
        """UniXNU clears sdam@7148 with the same SPMI channel transaction the kernel uses to set it.

        sdam71_chn_wr8() from the XNU series and BgRebootReasonWrite() from board/opd2515/unixnu-patches run
        against one model of the PPID 0x071 channel registers. Both must write WDATA0 (+0x10) and then CMD (+0x00)
        with the same words: opcode 0 (extended register write) in bits [31:27], register 0x48 in bits [11:4] and
        byte count 0 (one byte) in bits [2:0]; and both must succeed only on a status of exactly DONE.
        """
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the encoding comparison")

        unixnu_patch = (BOARD_DIR / "unixnu-patches" / "0001-boot-one-shot-restart-to-android.patch").read_text(encoding="utf-8")
        lib = "package/UniXNUPkg/Library/UniXNULib"
        bootguard = re.search(rf"^diff --git a/{lib}/BootGuard\.c .*?(?=^diff --git |\Z)", unixnu_patch, re.M | re.S)
        self.assertIsNotNone(bootguard)
        added = "".join(line[1:] + "\n" for line in bootguard.group(0).splitlines() if line.startswith("+") and not line.startswith("+++"))
        start = added.index("STATIC\nBOOLEAN\nBgRebootReasonWrite (")
        uefi_func = added[start:added.index("\n}\n", start) + 3]
        header = re.search(rf"^diff --git a/{lib}/RebootRequest\.h .*?(?=^diff --git |\Z)", unixnu_patch, re.M | re.S)
        self.assertIsNotNone(header)
        sdam_reg = re.search(r"^\+#define UNIXNU_RR_SDAM_REG\s+(0x[0-9A-Fa-f]+U)$", header.group(0), re.M)
        self.assertIsNotNone(sdam_reg)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            source = _series_source(tmp_dir, "bsd/dev/sm8845_usbcon.c")
            start = source.index("static int\nsdam71_chn_wr8(")
            kernel_func = source[start:source.index("\n}\n", start) + 3]
            define = re.search(r"^#define SDAM_REG_RESTART_REASON\s+0x[0-9a-f]+u", source, re.M)
            self.assertIsNotNone(define)
            harness = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef unsigned char BOOLEAN;
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
#define VOID void
#define IN
#define STATIC static
#define TRUE ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)
@DEFINE@
#define UNIXNU_RR_SDAM_REG @SDAM_REG@
/* UniXNU BootGuard.c: SPMI_STATUS_DONE is bit 0 of the channel status register. */
#define SPMI_STATUS_DONE 1U
#define CHN 0x40000000u
struct op { uint32_t off, val; };
static struct op ops[64];
static int nops, failed;
static uint32_t status_word;
static uint32_t rd(vm_offset_t a) {
    if (a == CHN + 0x08u) return status_word;
    printf("unexpected read at +0x%x\n", (unsigned)(a - CHN)); failed = 1; return 0;
}
static void wr(vm_offset_t a, uint32_t v) {
    if (nops < 64) { ops[nops].off = (uint32_t)(a - CHN); ops[nops].val = v; nops++; }
}
static void dsb(void) {}
static void wait_us(uint32_t us) { (void)us; }
static struct { bool sdam_wr_ok; vm_offset_t sdam_chn; } u;
static struct { BOOLEAN Ready; UINT64 ObsBase; UINT64 ChnBase; } mBgSpmi;
static UINT32 BgMmioRd32(UINT64 a) { return rd((vm_offset_t)a); }
static void BgMmioWr32(UINT64 a, UINT32 v) { wr((vm_offset_t)a, v); }
@KERNEL@
@UEFI@
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)
struct run { int ok; struct op ops[64]; int nops; };
static struct run kernel(uint8_t v, uint32_t status, bool ready) {
    struct run r; uint32_t st = 0;
    memset(&r, 0, sizeof(r)); nops = 0; status_word = status;
    u.sdam_wr_ok = ready; u.sdam_chn = ready ? CHN : 0;
    r.ok = sdam71_chn_wr8(SDAM_REG_RESTART_REASON, v, &st) == 0;
    memcpy(r.ops, ops, sizeof(ops)); r.nops = nops;
    return r;
}
static struct run uefi(uint8_t v, uint32_t status, bool ready) {
    struct run r;
    memset(&r, 0, sizeof(r)); nops = 0; status_word = status;
    mBgSpmi.Ready = ready; mBgSpmi.ChnBase = ready ? CHN : 0;
    r.ok = BgRebootReasonWrite(NULL, v) != FALSE;
    memcpy(r.ops, ops, sizeof(ops)); r.nops = nops;
    return r;
}
int main(void) {
    const uint8_t values[] = { 0x00, 0x01, 0x7c, 0x7d, 0xfe, 0xff };
    const uint32_t statuses[] = { 0x1u, 0x3u, 0x5u, 0x9u, 0x0u };
    CHECK(UNIXNU_RR_SDAM_REG == SDAM_REG_RESTART_REASON);
    for (unsigned i = 0; i < sizeof(values); i++) {
        for (unsigned j = 0; j < sizeof(statuses) / sizeof(statuses[0]); j++) {
            struct run k = kernel(values[i], statuses[j], true);
            struct run e = uefi(values[i], statuses[j], true);
            CHECK(k.ok == e.ok);
            CHECK(k.ok == (statuses[j] == 0x1u));
            CHECK(k.nops == 2 && e.nops == 2);
            CHECK(memcmp(k.ops, e.ops, sizeof(k.ops)) == 0);
            CHECK(e.ops[0].off == 0x10u && e.ops[0].val == values[i]);
            CHECK(e.ops[1].off == 0x00u);
            uint32_t cmd = e.ops[1].val;
            CHECK((cmd >> 27) == 0u);                    /* opcode 0: extended register write */
            CHECK(((cmd >> 4) & 0xffu) == 0x48u);        /* register offset in the PPID 0x071 peripheral */
            CHECK((cmd & 0x7u) == 0u);                   /* byte count 0: one byte */
            CHECK((cmd & ~0xff0u) == 0u);                /* nothing else set */
        }
    }
    /* No usable channel: neither side touches the registers. */
    struct run k = kernel(0x7c, 0x1u, false);
    struct run e = uefi(0x7c, 0x1u, false);
    CHECK(!k.ok && !e.ok && k.nops == 0 && e.nops == 0);
    return failed;
}
""".replace("@DEFINE@", define.group(0)).replace("@SDAM_REG@", sdam_reg.group(1)).replace("@KERNEL@", kernel_func).replace("@UEFI@", uefi_func)
            c_file = tmp_dir / "sdam_write_encoding.c"
            bin_file = tmp_dir / "sdam_write_encoding"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fsanitize=address,undefined",
                 str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Encoding comparison failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_esp_upgrade_refuses_reset_before_staging(self) -> None:
        import io
        import tempfile

        with mock.patch.object(sys, "path", [str(RELEASE_ROOT / "scripts"), *sys.path]):
            import prepare_esp_upgrade as peu

        def extract(_image: Path, dest: Path) -> str:
            for name in peu.PAYLOAD_FILES:
                (dest / name).write_bytes(b"payload")
            return '[[entry]]\ntype = "xnu"\nargs = "-v data-reset=1"\n'

        with tempfile.TemporaryDirectory() as tmp:
            image, out = Path(tmp) / "once.img", Path(tmp) / "stage"
            image.touch()
            argv = ["prepare_esp_upgrade.py", str(image), "--out", str(out)]
            with (
                mock.patch.object(sys, "argv", argv),
                mock.patch.object(sys, "stdout", io.StringIO()),
                mock.patch.object(sys, "stderr", io.StringIO()) as err,
                mock.patch.object(peu, "extract_ramdisk_bytes", return_value=b""),
                mock.patch.object(peu, "extract_from_fat32", extract),
            ):
                self.assertNotEqual(peu.main(), 0)
            self.assertIn("data-reset", err.getvalue())
            self.assertFalse(out.exists())

    def test_esp_ui_scale_with_inline_comment(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        original = 'version = 1\r\n[ui] # menu\r\nscale = 7 # portrait\r\n[kits]\r\nautoload = false\r\n'
        updated, changed = peu.ensure_ui_scale(original, 4)
        self.assertTrue(changed)
        self.assertEqual(tomllib.loads(updated), {
            "version": 1, "ui": {"scale": 4}, "kits": {"autoload": False},
        })
        self.assertIn("# portrait", updated)
        self.assertIn("[kits]\r\nautoload = false\r\n", updated)
        self.assertEqual(peu.ensure_ui_scale(updated, 4), (updated, False))

    def test_esp_option_insertion_after_unterminated_line(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1\n[ui]', 'version = 1\n[ui]\n# menu'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_ui_scale(source, 4)
                self.assertEqual(tomllib.loads(updated)["ui"]["scale"], 4)
        for source in ('version = 1\n[boot]', 'version = 1\n[boot]\ntimeout = 3',
                       'version = 1\n[boot] # menu\ntimeout = 3'):
            with self.subTest(source=source):
                updated, _ = peu.ensure_boot_guard(source)
                self.assertEqual(tomllib.loads(updated)["boot"]["fallback"], "macos-stable")
                self.assertEqual(tomllib.loads(updated)["boot"]["max_failures"], 2)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_esp_boot_guard_preserves_root_keys_and_slots(self) -> None:
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import prepare_esp_upgrade as peu

        for source in ('version = 1', 'version = 1\n\n[[entry]]\nid = "macos-stable"\nargs = "old"\n'):
            with self.subTest(source=source):
                before = tomllib.loads(source)
                updated, changed = peu.ensure_boot_guard(source)
                after = tomllib.loads(updated)
                self.assertTrue(changed)
                self.assertEqual(after.pop("boot"), {
                    "fallback": "macos-stable", "max_failures": 2,
                    "boot_guard_platform": "qcom-sm8845",
                })
                self.assertEqual(after, before)
                self.assertEqual(peu.ensure_boot_guard(updated), (updated, False))

    def test_display_override_plist_contents(self) -> None:
        name = "DisplayVendorID-610/DisplayProductID-756e6b6e"
        data = plistlib.loads((RELEASE_ROOT / "tools/tablet" / name).read_bytes())
        # SkyLight looks the file up by the hexadecimal vendor and product numbers of the display.
        self.assertEqual(name, f"DisplayVendorID-{data['DisplayVendorID']:x}/DisplayProductID-{data['DisplayProductID']:x}")
        # The default stays at the panel's own pixels, 840x1260 points at 2x.
        self.assertEqual(data["default-resolution"], struct.pack(">III", 840, 1260, 0))
        # Backing sizes of 672x1008 points (2.5x) and 640x960 points (2.625x), both within the panel.
        self.assertEqual(data["scale-resolutions"], [struct.pack(">II", 1344, 2016), struct.pack(">II", 1280, 1920)])

    def test_display_scaling_limits_of_the_driver(self) -> None:
        src = BUILD_DRIVERS_PY.read_text(encoding="utf-8")
        self.assertIn('putNumber(scaling,"RGBLayer_MaxScale",opd2515_disp::rgbLayerMaxScale(dpout))', src)
        self.assertIn('putNumber(scaling,"RGBLayer_MinScaleFraction",1)', src)
        # The product number is part of the display's identity, which saved display settings refer to.
        self.assertIn('putNumber(product,"ProductID",0x2515)', src)

    def _check_shared_cache_text_fixups(self, entries: list[str], dsc_dir: Path) -> None:
        entries = [entry for entry in entries if entry.startswith("dyld_shared_cache_")]
        self.assertTrue(entries)
        for entry in entries:
            name, off, orig, _ = entry.split(",")
            with self.subTest(entry=entry), open(dsc_dir / name, "rb") as f:
                f.seek(int(off, 16))
                self.assertEqual(f.read(len(orig) // 2).hex(), orig)
        # The WiFiCloudSyncEngine entries patch a `mov w5, #1`, which is common in the subcache; each 16-byte original
        # occurs exactly once.
        data = (dsc_dir / "dyld_shared_cache_arm64e.40").read_bytes()
        wcse = [entry.split(",") for entry in entries if entry.split(",")[2][16:24] == "25008052"]
        self.assertEqual(len(wcse), 2)
        for name, off, orig, _ in wcse:
            self.assertEqual(data.count(bytes.fromhex(orig)), 1, f"{name}+0x{off}")

    @unittest.skipUnless(os.environ.get("OPD_DSC_DIR"), "OPD_DSC_DIR: folder with the 26C5035r dyld_shared_cache files")
    def test_shared_cache_text_fixups_match_the_cache(self) -> None:
        board = tomllib.loads((BOARD_DIR / "board.toml").read_text(encoding="utf-8"))
        self._check_shared_cache_text_fixups(board["payload"]["text_fixups"], Path(os.environ["OPD_DSC_DIR"]))

    @unittest.skipUnless(os.environ.get("OPD_DSC_DIR_26C91"), "OPD_DSC_DIR_26C91: folder with the 26C91 dyld_shared_cache files")
    def test_shared_cache_text_fixups_match_the_26c91_cache(self) -> None:
        board = tomllib.loads((BOARD_DIR / "board.toml").read_text(encoding="utf-8"))
        entries = board["os_overrides"]["macos-27.3.1-26C91"]["payload"]["text_fixups"]
        self._check_shared_cache_text_fixups(entries, Path(os.environ["OPD_DSC_DIR_26C91"]))

    def test_display_rounded_corners_text_fixups_and_adt(self) -> None:
        board_toml = (BOARD_DIR / "board.toml").read_text(encoding="utf-8")

        # 1. [adt.product.u32] invariants for OPD2515's 4-corner rounded display (no camera notch/island)
        prod_m = re.search(r"\[adt\.product\.u32\](.*?)(?:\n\[|\Z)", board_toml, re.S)
        self.assertIsNotNone(prod_m, "board.toml missing [adt.product.u32] section")
        prod_sec = prod_m.group(1)
        self.assertRegex(prod_sec, r'(?m)^"artwork-device-subtype"\s*=\s*1986\b')
        self.assertRegex(prod_sec, r'(?m)^"has-round-cornered-mac-display"\s*=\s*1\b')
        self.assertRegex(prod_sec, r'(?m)^"partially-occluded-display"\s*=\s*0\b')

        # 2. Validate every text_fixups entry against XNU native-text-fixup.patch constraints
        tf_m = re.search(r"(?m)^text_fixups\s*=\s*\[(.*?)^\]", board_toml, re.S)
        self.assertIsNotNone(tf_m, "board.toml missing text_fixups array")
        tf_body = re.sub(r"#.*", "", tf_m.group(1))
        entries = re.findall(r'"([^"]+)"', tf_body)
        self.assertLessEqual(
            len(entries), 64,
            f"text_fixups exceeds CS_TEXT_FIXUP_MAX=64 ({len(entries)} entries)",
        )
        # Ensure XNU patch bumping CS_TEXT_FIXUP_MAX to 64 is wired into series
        xnu_series = (BOARD_DIR / "patches" / "xnu" / "series").read_text(encoding="utf-8")
        self.assertIn("0038-opd2515-text-fixup-max-64.patch", xnu_series)
        seen_keys: set[tuple[str, int]] = set()
        parsed: dict[tuple[str, int], tuple[bytes, bytes]] = {}
        for entry in entries:
            self.assertLess(len(entry), 160, f"text_fixup entry exceeds 160-byte XNU buffer: {entry}")
            parts = entry.split(",")
            self.assertEqual(len(parts), 4, f"Malformed text_fixup entry: {entry}")
            name, off_hex, orig_hex, repl_hex = parts
            self.assertTrue(name, f"Empty target name in text_fixup: {entry}")
            off = int(off_hex, 16)
            self.assertEqual(off % 4, 0, f"Unaligned ARM64 instruction offset 0x{off:x} in {entry}")
            orig = bytes.fromhex(orig_hex)
            repl = bytes.fromhex(repl_hex)
            self.assertEqual(len(orig), len(repl), f"Mismatched orig/repl length in {entry}")
            self.assertGreater(len(orig), 0, f"Empty patch bytes in {entry}")
            self.assertLessEqual(len(orig), 16, f"Fixup exceeds CS_TEXT_FIXUP_BYTES=16: {entry}")
            self.assertNotEqual(orig, repl, f"No-op text_fixup entry: {entry}")
            self.assertLessEqual(
                (off & 0xFFF) + len(orig), 0x1000,
                f"text_fixup crosses 4K page boundary: {entry}",
            )
            key = (name, off)
            self.assertNotIn(key, seen_keys, f"Duplicate text_fixup target {name}+0x{off:x}")
            seen_keys.add(key)
            parsed[key] = (orig, repl)

        # 3. Required rounded-corner, orientation-aware Menu Bar height, ATLM cursor & DP mirroring fixups (26C5035r)
        # QuartzCore IOMFBDisplay::clone_update: allow MetalContext::copy_surface GPU fallback for Display Mirroring
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x5DFDE50), parsed)
        # QuartzCore AppleDisplay::update_display_limits: `strb w8, [x27, #0x10]` stores 0, so scaled modes are enlarged by the GPU
        self.assertEqual(
            parsed[("dyld_shared_cache_arm64e.03", 0x5AF8268)],
            (struct.pack("<I", 0x39004368), struct.pack("<I", 0x39004368 | 0x1F)),
        )
        # CoreUI part=9 (Dynamic Island) suppression
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD28C), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x6FCD7B4), parsed)
        # SkyLight evaluate_display_parts 4-corner geometric-mean 117px radius
        for base in (0x246C398, 0x246C40C, 0x246C480, 0x246C4F4):
            self.assertIn(("dyld_shared_cache_arm64e.01", base), parsed)
            self.assertIn(("dyld_shared_cache_arm64e.01", base + 0x10), parsed)
        # SkyLight evaluate_display_parts orientation-aware Menu Bar height (Portrait 62pt / Landscape 40pt,
        # external flat displays fall through to default 30pt)
        for off in (0x246C614, 0x246C624, 0x246C634):
            self.assertIn(("dyld_shared_cache_arm64e.01", off), parsed)
        # SkyLight ATLM 117px 4-corner cursor clamping (get_simplified_corner_path 9 chunks + WSCursorRestriction commit)
        for idx in range(9):
            self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C06E4 + idx * 16), parsed)
        self.assertIn(("dyld_shared_cache_arm64e.01", 0x24C0AF8), parsed)
        self.assertEqual(parsed[("dyld_shared_cache_arm64e.01", 0x24C0AF8)], (bytes.fromhex("60010037"), bytes.fromhex("20010037")))
        # MenuBarAgent (+/-31.0 pt) + AppKit NSMenuBarRepresentation (+31.0 pt) outer horizontal padding
        for off in (0x436410, 0x447874, 0x44802C, 0x448604, 0x448E74, 0x448E9C):
            self.assertIn(("MenuBarAgent", off), parsed)
            orig, repl = parsed[("MenuBarAgent", off)]
            self.assertEqual(len(orig), 4)
            o_word = int.from_bytes(orig, "little")
            r_word = int.from_bytes(repl, "little")
            self.assertEqual(o_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(r_word & 0xFFE01FE0, 0x1E601000)
            self.assertEqual(o_word & 0x1F, r_word & 0x1F)
            self.assertIn((o_word >> 13) & 0xFF, (0x34, 0xB4))
            self.assertEqual((r_word >> 13) & 0xFF, ((o_word >> 13) & 0xFF) + 0x0B)
        self.assertIn(("dyld_shared_cache_arm64e.03", 0x263F27C), parsed)
        # Sharing.framework -[SFDevice updateWithRPIdentity:] case 2 (SameAccountDevice) DF 0x08 <MyiCloud> fixup
        self.assertIn(("dyld_shared_cache_arm64e.07", 0x62C9FF8), parsed)
        self.assertEqual(
            parsed[("dyld_shared_cache_arm64e.07", 0x62C9FF8)],
            (bytes.fromhex("60010036"), bytes.fromhex("1f2003d5")),
        )
        # sharingd -[SDHotspotAgent _companionLinkShouldStart] Instant Hotspot bypass for empty IDS count
        self.assertIn(("sharingd", 0x116E8), parsed)
        self.assertEqual(
            parsed[("sharingd", 0x116E8)],
            (bytes.fromhex("8b000054"), bytes.fromhex("1f2003d5")),
        )
        # WiFiCloudSyncEngine readStoreValueForKey: both waitUntilDone arguments become NO (mov w5, #1 -> mov w5, #0).
        # A bare `mov w5, #1` occurs 1430 times in that subcache, so each entry also matches `mov x2; mov x4` before and
        # the bl after; only the w5 word changes. The 26C91 entries have the same shape.
        wcse_26c91 = {
            (f[0], int(f[1], 16)): (bytes.fromhex(f[2]), bytes.fromhex(f[3]))
            for f in (e.split(",") for e in tomllib.loads(board_toml)["os_overrides"]["macos-27.3.1-26C91"]["payload"]["text_fixups"])
        }
        for entries_of_build, off, orig_hex in (
            (parsed, 0x6D0FFD8, "e20314aae40315aa25008052e7223d94"),
            (parsed, 0x6D10070, "e20315aae40314aa25008052c1223d94"),
            (wcse_26c91, 0x77CFFD8, "e20314aae40315aa25008052a7871294"),
            (wcse_26c91, 0x77D0070, "e20315aae40314aa2500805281871294"),
        ):
            with self.subTest(offset=hex(off)):
                self.assertIn(("dyld_shared_cache_arm64e.40", off), entries_of_build)
                orig, repl = entries_of_build[("dyld_shared_cache_arm64e.40", off)]
                self.assertEqual(orig.hex(), orig_hex)
                self.assertEqual(orig[8:12], bytes.fromhex("25008052"))
                self.assertEqual(orig[15] & 0xFC, 0x94, "the call after it is a bl")
                self.assertEqual(repl, orig[:8] + bytes.fromhex("05008052") + orig[12:])
        for entries_of_build in (parsed, wcse_26c91):
            for (name, off), (orig, _) in entries_of_build.items():
                if name.startswith("dyld_shared_cache_"):
                    self.assertNotEqual(orig, bytes.fromhex("25008052"), f"bare mov w5, #1 at {name}+0x{off:x}")
        # AudioAccessoryServices _ensureXPCStarted: "no console user" is not reported as a server death.
        # Only the bl to _handleServerDied changes; the instructions around it identify the branch.
        self.assertIn(("dyld_shared_cache_arm64e.17", 0x162DCAC), parsed)
        orig, repl = parsed[("dyld_shared_cache_arm64e.17", 0x162DCAC)]
        self.assertEqual(orig.hex(), "e00314aa14599895a8624db91fc90071")
        self.assertEqual(orig[7] & 0xFC, 0x94, "the replaced instruction is a bl")
        self.assertEqual(repl, orig[:4] + bytes.fromhex("1f2003d5") + orig[8:])
        # rapportd RPRemoteDisplayDaemon BLE MyiCloud peer null-safe IDS fallback + camera capabilities query
        self.assertIn(("rapportd", 0xCF2EC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xCF2EC)],
            (bytes.fromhex("740500b5"), bytes.fromhex("2b000014")),
        )
        self.assertIn(("rapportd", 0xDB3BC), parsed)
        self.assertEqual(
            parsed[("rapportd", 0xDB3BC)],
            (bytes.fromhex("c0110054"), bytes.fromhex("1f2003d5")),
        )
        # UniXNU 26C5035r profile includes zero-conflict USB-C networking / iOS host kexts when checked out
        prof_toml = UNIXNU_DIR / "profiles" / "os" / "macos-27.3-26C5035r" / "profile.toml"
        if prof_toml.is_file():
            prof_txt = prof_toml.read_text(encoding="utf-8")
            for kext_id in (
                "com.apple.driver.usb.cdc.ncm",
                "com.apple.driver.usb.cdc.ecm",
                "com.apple.driver.usb.AppleUSBHostiOSDevice",
                "com.apple.macos.driver.AppleUSBEthernetHost",
            ):
                self.assertIn(f'"{kext_id}"', prof_txt, f"profile.toml missing USB-C Continuity kext {kext_id}")

    def test_build_identity_without_release_tags(self) -> None:
        import ast
        import hashlib
        import tempfile
        from unittest import mock

        # Importing the whole driver builder would start a macOS kernel build.
        # Compile just the production identity function against real Git checkouts.
        tree = ast.parse(BUILD_DRIVERS_PY.read_text(encoding="utf-8"))
        fn = next(n for n in tree.body if isinstance(n, ast.FunctionDef)
                  and n.name == "_detect_opd_build_identity")
        ns = dict(os=os, subprocess=subprocess, hashlib=hashlib, Path=Path)
        exec(compile(ast.Module(body=[fn], type_ignores=[]), str(BUILD_DRIVERS_PY), "exec"), ns)
        detect = ns[fn.name]

        def git(repo: Path, *args: str) -> str:
            return subprocess.check_output(["git", "-C", str(repo), *args], text=True).strip()

        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(
            os.environ, {"HOME": tmp, "PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1"}, clear=True
        ):
            tagged, shallow = Path(tmp) / "source", Path(tmp) / "shallow"
            package = Path("board/opd2515/package")
            (tagged / package).mkdir(parents=True)
            (tagged / package / "driver.cpp").write_text("original")
            git(tagged, "init", "-q")
            git(tagged, "add", "board")
            git(tagged, "config", "user.name", "Test")
            git(tagged, "config", "user.email", "test@example.invalid")
            git(tagged, "commit", "-qm", "fixture")
            git(tagged, "tag", "v0.5.2")
            git(tagged, "clone", "-q", "--depth=1", "--no-tags", tagged.as_uri(), str(shallow))
            sha = git(shallow, "rev-parse", "--short=8", "HEAD")
            script = Path("board/opd2515/scripts") / BUILD_DRIVERS_PY.name
            ns["__file__"] = str(shallow / script)
            ns["KITS"] = tagged / package
            self.assertEqual(detect(), (sha, "v0.5.2", f"{sha}-clean", False))

            # A tagless personal build must not claim v0.5.0 (issue #139).
            ns["KITS"] = shallow / package
            with self.subTest(case="no tags"):
                self.assertEqual(detect(), (sha, "unknown", f"{sha}-clean", False))

            # A second checkout must not supply a tag or hide dirty board sources.
            git(tagged, "commit", "--allow-empty", "-qm", "unrelated version")
            git(tagged, "tag", "v0.6.0")
            ns["__file__"] = str(tagged / script)
            (shallow / package / "driver.cpp").write_text("edited")
            with self.subTest(case="separate script checkout"):
                actual_sha, release, build_id, dirty = detect()
                self.assertEqual((actual_sha, release, dirty), (sha, "unknown", True))
                self.assertRegex(build_id, rf"^{sha}-[0-9a-f]{{8}}$")

            # board/opd2515/RELEASE names the version of the tree the drivers come from, tags or not.
            (shallow / "board/opd2515/RELEASE").write_text("v0.5.3-own.1\n")
            with self.subTest(case="release file"):
                self.assertEqual(detect()[1], "v0.5.3-own.1")

            os.environ.update(OPD_BUILD_SHA="abcd1234", OPD_BUILD_RELEASE="v0.5.3")
            self.assertEqual(detect()[:2], ("abcd1234", "v0.5.3"))
            os.environ["OPD_BUILD_ID"] = "ota-test"
            self.assertEqual(detect(), ("abcd1234", "v0.5.3", "ota-test", False))

    def test_build_identity_wiring_and_parser(self) -> None:
        # 1. Static invariants across build-opd2515-drivers.py, Opd2515HwMon.cpp, and build_and_audit.sh
        drv_py = BUILD_DRIVERS_PY.read_text(encoding="utf-8")
        self.assertIn("OPD2515_BUILD_ID", drv_py)
        self.assertIn("build-identity.json", drv_py)
        self.assertIn("dirty_tag", drv_py)

        hwmon_cpp = (BOARD_DIR / "package" / "Opd2515HwMon.cpp").read_text(encoding="utf-8")
        self.assertIn("build_id=%s slot=%s", hwmon_cpp)
        self.assertIn("[opd-id] build_id=%s", hwmon_cpp)
        self.assertIn("opd2515_boot_guard_slot_name", hwmon_cpp)

        build_sh = (RELEASE_ROOT / "scripts" / "build_and_audit.sh").read_text(encoding="utf-8")
        self.assertIn(".meta.json", build_sh)
        self.assertIn("build-identity.json", build_sh)

        # 2. Functional parser & mismatch tests against workspace scripts/pad_connect.py (if present)
        pad_connect_py = RELEASE_ROOT.parent / "scripts" / "pad_connect.py"
        if pad_connect_py.is_file():
            import importlib.util
            spec = importlib.util.spec_from_file_location("_opd_pad_connect_test", pad_connect_py)
            assert spec and spec.loader
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)

            # New format with build_id + slot + spaces in __DATE__
            p_new = mod.parse_build_info(
                "release=v0.5.0 git=19719f5a sha=19719f5a abi=v1 boot=ramdisk vroot=abc123 "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_09:20:01 model=OPD2515 klog_ring=524288 "
                "build_id=19719f5a-7c3e91b2 slot=ramdisk",
                boottime_raw="{ sec = 1797873600, usec = 0 } Mon Dec 21 09:20:00 2026",
            )
            self.assertEqual(p_new["build_id"], "19719f5a-7c3e91b2")
            self.assertEqual(p_new["boot"], "ramdisk")
            self.assertEqual(p_new["slot"], "ramdisk")
            self.assertEqual(p_new["built"], "Dec 21 2026_09:20:01")
            self.assertEqual(p_new["boottime_sec"], 1797873600)

            # Legacy v0.5.0 ESP format without build_id= or slot=
            p_old = mod.parse_build_info(
                "release=v0.5.0 git=a1c5002f sha=a1c5002f abi=v1 boot=esp vroot=51a95d "
                "esp_found=1 esp_rw=0 built=Dec 21 2026_02:12:33 model=OPD2515 klog_ring=524288",
                boot_guard_raw="sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 confirmed=1",
            )
            self.assertEqual(p_old["build_id"], "a1c5002f")
            self.assertEqual(p_old["boot"], "esp")
            self.assertEqual(p_old["slot"], "stable")

            # Serial [opd-id] line
            p_ser = mod.parse_build_info(
                "build_id=19719f5a-clean release=v0.5.0 git=19719f5a boot=ramdisk slot=ramdisk built=Dec 21 2026_09:25:00"
            )
            self.assertEqual(p_ser["build_id"], "19719f5a-clean")
            self.assertEqual(p_ser["slot"], "ramdisk")

            # Comparison logic: match vs build_id mismatch vs boot mismatch
            meta = {"build_id": "19719f5a-7c3e91b2"}
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="ramdisk")["status"], "match")
            self.assertEqual(mod.compare_build_identity(p_old, meta)["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity(p_new, meta, expect_boot="esp")["status"], "mismatch")
            self.assertEqual(mod.compare_build_identity({}, meta)["status"], "offline")

    def test_dyld_pager_peek_propagates_interrupted_and_busy(self) -> None:
        """Regression guard: 4K dyld_pager_peek must propagate VM_FAULT_INTERRUPTED /
        VM_FAULT_BUSY to vm_fault (MACH_SEND_INTERRUPTED / KERN_ALREADY_WAITING)
        instead of turning async signals (e.g. Go SIGURG) into fatal SIGBUS,
        and must put peeked backing pages on the speculative queue so they are reclaimable.
        """
        patch = (XNU_DIR / "0009-darwin26-4k-dyld-pager-and-abi.patch").read_text(encoding="utf-8")

        peek_m = re.search(
            r"^\+dyld_pager_peek\((.*?)\n\+\}\n",
            patch,
            re.S | re.M,
        )
        self.assertIsNotNone(peek_m, "dyld_pager_peek() block missing in 0009 patch")
        assert peek_m is not None
        peek_body = peek_m.group(1)

        # Must re-init local_fault and top_page inside retry: so shadow offsets don't accumulate
        self.assertRegex(
            peek_body,
            r"\+retry:\s*\n\+\tlocal_fault = \*fault_info;\s*\n\+\tlocal_fault\.lo_offset = backing_offset;\s*\n\+\tlocal_fault\.hi_offset = backing_offset \+ PAGE_SIZE;",
        )
        self.assertIn("+\ttop_page = VM_PAGE_NULL;", peek_body)

        # Must mirror dyld_pager_data_request()'s vm_fault_page() return-code mapping
        for needle in (
            "+\tcase VM_FAULT_INTERRUPTED:\n+\t\treturn MACH_SEND_INTERRUPTED;",
            "+\tcase VM_FAULT_MEMORY_ERROR:\n+\t\treturn error_code ? error_code : KERN_MEMORY_ERROR;",
            "+\tcase VM_FAULT_BUSY:\n+\t\treturn KERN_ALREADY_WAITING;",
            "+\t\t\tvm_page_speculate(page, FALSE);",
        ):
            self.assertIn(needle, peek_body, f"Missing {needle!r} in dyld_pager_peek()")
        self.assertNotIn("return KERN_RESOURCE_SHORTAGE;", peek_body)

        # dyld_pager_data_request() must bypass SLIDE_ERROR / panic_on_dyld_issue on transient retry codes
        req_idx = patch.find("dyld_pager_data_request(")
        self.assertGreater(req_idx, 0)
        req_body = patch[req_idx:]
        self.assertIn(
            "+\t\t\t\t\tif (kr == MACH_SEND_INTERRUPTED || kr == KERN_ALREADY_WAITING) {\n+\t\t\t\t\t\tgoto done;\n+\t\t\t\t\t}",
            req_body,
        )

    def test_osproductversion_cap_same_source_host_behavior(self) -> None:
        """Compile and run the exact opd2515_osver_cap.h from patch 0048 under ASan+UBSan."""
        import shutil
        import tempfile

        patch_path = XNU_DIR / "0048-opd2515-osproductversion-cap-proc-filter.patch"
        patch_text = patch_path.read_text(encoding="utf-8")

        # Extract bsd/kern/opd2515_osver_cap.h verbatim from the unified diff.
        m = re.search(
            r"^diff --git a/bsd/kern/opd2515_osver_cap\.h b/bsd/kern/opd2515_osver_cap\.h\n"
            r"(?:[^\n]*\n)*?@@ [^\n]+ @@\n(.*?)(?=^diff --git |\Z)",
            patch_text,
            re.M | re.S,
        )
        self.assertIsNotNone(m, "0048 patch missing bsd/kern/opd2515_osver_cap.h diff block")
        assert m is not None
        header_lines = [
            line[1:] for line in m.group(1).splitlines()
            if line.startswith("+") and not line.startswith("+++")
        ]
        header_src = "\n".join(header_lines) + "\n"
        self.assertIn("opd2515_osver_cap_resolve", header_src)

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available for same-source opd2515_osver_cap.h test")

        harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "opd2515_osver_cap.h"

int main(void) {
    const char *list = "Skydive,SkydiveHelper,SkyComputerUseService,CUALockScreenGuardian,Codex+Computer+Use";

    /* Positive cases on macOS 27.3 Beta 1 (26C5035r) */
    const char *r1 = opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.3");
    assert(r1 != NULL && strcmp(r1, "27.2") == 0);
    const char *r2 = opd2515_osver_cap_resolve(list, "SkydiveHelper", "26C5035r", "27.3.0");
    assert(r2 != NULL && strcmp(r2, "27.2") == 0);
    const char *r3 = opd2515_osver_cap_resolve(list, "SkyComputerUseService", "26C5035r", "27.3");
    assert(r3 != NULL && strcmp(r3, "27.2") == 0);
    const char *r4 = opd2515_osver_cap_resolve(list, "CUALockScreenGuardian", "26C5035r", "27.3");
    assert(r4 != NULL && strcmp(r4, "27.2") == 0);

    /* '+' space escape matches space in proc_best_name, not literal '+' or '_' */
    const char *r5 = opd2515_osver_cap_resolve(list, "Codex Computer Use", "26C5035r", "27.3");
    assert(r5 != NULL && strcmp(r5, "27.2") == 0);
    assert(opd2515_osver_cap_resolve(list, "Codex_Computer_Use", "26C5035r", "27.3") == NULL);

    /* Non-matching processes and prefix/suffix traps must stay uncapped */
    assert(opd2515_osver_cap_resolve(list, "launchd", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "WindowServer", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "ChatGPT", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Sky", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive2", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, NULL, "26C5035r", "27.3") == NULL);

    /* Self-disables automatically on any other OS build (e.g. 26C5056a Beta 3 / 26C62 final) */
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C62", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5056a", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26A434", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", NULL, "27.3") == NULL);

    /* Self-disables on any other product version (including "27.30" prefix trap) */
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.2") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.4") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "27.30") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "26.5") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", "") == NULL);
    assert(opd2515_osver_cap_resolve(list, "Skydive", "26C5035r", NULL) == NULL);

    /* Hot-disable tokens and malformed comma lists */
    assert(opd2515_osver_cap_resolve("0", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve("none", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve("", "Skydive", "26C5035r", "27.3") == NULL);
    assert(opd2515_osver_cap_resolve(NULL, "Skydive", "26C5035r", "27.3") == NULL);
    const char *r6 = opd2515_osver_cap_resolve(",,Skydive,,", "Skydive", "26C5035r", "27.3");
    assert(r6 != NULL && strcmp(r6, "27.2") == 0);
    assert(opd2515_osver_cap_resolve(",,,", "Skydive", "26C5035r", "27.3") == NULL);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            (tmp_dir / "opd2515_osver_cap.h").write_text(header_src, encoding="utf-8")
            c_file = tmp_dir / "test_osver_cap.c"
            bin_file = tmp_dir / "test_osver_cap"
            c_file.write_text(harness, encoding="utf-8")
            compile_cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wstrict-prototypes",
                "-Wmissing-prototypes", "-Wcast-qual", "-fsanitize=address,undefined",
                f"-I{tmp_dir}", str(c_file), "-o", str(bin_file),
            ]
            c_res = subprocess.run(compile_cmd, capture_output=True, text=True, timeout=30)
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stdout}\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=30)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_simulator_runtime_same_source_host_behavior(self) -> None:
        """Compile and run the bindfs_ioctl, native_owner_macos_sim_host_libs and cryptexd readiness code of patch 0051."""
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available")
        patch_text = (XNU_DIR / "0051-opd2515-simulator-runtime.patch").read_text(encoding="utf-8")
        after = "\n".join(line[1:] for line in patch_text.splitlines() if line[:1] in ("+", " "))
        bodies = []
        for name in ("bindfs_ioctl", "native_owner_macos_sim_host_libs"):
            m = re.search(rf"^static \w+\n{name}\(.*?^}}\n", after, re.M | re.S)
            self.assertIsNotNone(m, f"{name} missing from 0051")
            assert m is not None
            bodies.append(m.group(0))
        view = re.search(r"^\tstatic const char \*const points\[\].*?^\t\tnative_cryptexd_ready = [^\n]*\n", after, re.M | re.S)
        self.assertIsNotNone(view, "cryptexd readiness code missing from 0051")
        assert view is not None
        bodies.append("static void view(proc_t p, user_addr_t scratch) {\n" + view.group(0) + "\t}\n\t(void)probe;\n}\n")

        harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#undef ENOTSUP
#define ENOTSUP 45
#define FSIOC_GET_GRAFT_INFO 0xC0104A66ul
typedef struct { uint16_t ggi_count, ggi_graft_index; uint8_t ggi_is_in_graft, ggi_padding[3]; uint64_t ggi_buffer; } fsioc_get_graft_info_t;
struct vnop_ioctl_args { unsigned long a_command; char *a_data; };
typedef struct vnode *vnode_t;
typedef struct mount { vnode_t mnt_vnodecovered; } *mount_t;
struct vnode { mount_t v_mount; int iocount; };
typedef void *proc_t;
typedef uint64_t user_addr_t;
#define NULLVP ((vnode_t)0)
uint32_t opd2515_simrt;
vnode_t native_bindfs_boot_base, rootvnode;
static bool is_union;
static int binds, bind_error, state_error, native_cryptex_os_stage;
static bool native_cryptexd_ready;
#define MNT_UNION 0x20
static int native_gpu_addon_parents(proc_t p, user_addr_t s, const char *path) {
    (void)p; (void)s;
    return strstr(path, "cryptexd") ? state_error : 0;
}
bool native_union_is_root_top(mount_t mp);
bool native_union_is_root_top(mount_t mp) { return mp != 0 && is_union; }
static mount_t vnode_mount(vnode_t vp) { return vp->v_mount; }
static int vnode_getwithref(vnode_t vp) { vp->iocount++; return 0; }
static int vnode_put(vnode_t vp) { vp->iocount--; return 0; }
static int native_cryptex_os_bind(proc_t p, user_addr_t s, const char *from, const char *to, int flags) {
    (void)p; (void)s;
    if (!strcmp(to, "/System/Volumes/Preboot")) return bind_error;
    assert(!strcmp(from, "/usr/lib/system") && !strcmp(to, "/usr/lib/system") && flags == 0);
    assert(native_bindfs_boot_base == rootvnode->v_mount->mnt_vnodecovered && native_bindfs_boot_base->iocount == 1);
    binds++;
    return bind_error;
}
BODIES
int main(void) {
    union { fsioc_get_graft_info_t info; char bytes[16]; } u;
    struct vnop_ioctl_args args = {FSIOC_GET_GRAFT_INFO, u.bytes};
    memset(&u, 0xff, sizeof(u));
    assert(bindfs_ioctl(&args) == ENOTSUP && u.info.ggi_count == 0xffff);
    opd2515_simrt = 1;
    assert(bindfs_ioctl(&args) == 0 && u.info.ggi_count == 0 && u.info.ggi_graft_index == 0 && u.info.ggi_is_in_graft == 0);
    args.a_command++;
    assert(bindfs_ioctl(&args) == ENOTSUP);
    args.a_command--;
    args.a_data = 0;
    assert(bindfs_ioctl(&args) == ENOTSUP);

    struct vnode below = {0, 0};
    struct mount top = {&below};
    struct vnode root = {&top, 0};
    rootvnode = &root;
    is_union = true;
    opd2515_simrt = 0;
    native_owner_macos_sim_host_libs(0, 0);
    assert(binds == 0);
    opd2515_simrt = 1;
    is_union = false;
    native_owner_macos_sim_host_libs(0, 0);
    assert(binds == 0);
    is_union = true;
    native_owner_macos_sim_host_libs(0, 0);
    bind_error = EPERM;
    native_owner_macos_sim_host_libs(0, 0);
    assert(binds == 2 && native_bindfs_boot_base == 0 && below.iocount == 0);

    /* cryptexd is let through only with the switch on, its directories made and Preboot mounted. */
    static const struct { uint32_t simrt; int state, bind; bool ready; } cases[] = {
        {0, 0, 0, false}, {1, ENOSPC, 0, false}, {1, 0, EPERM, false}, {1, 0, 0, true},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        opd2515_simrt = cases[i].simrt;
        state_error = cases[i].state;
        bind_error = cases[i].bind;
        native_cryptexd_ready = false;
        view(0, 0);
        assert(native_cryptexd_ready == cases[i].ready);
    }
    return 0;
}
'''.replace("BODIES", "\n".join(bodies))
        with tempfile.TemporaryDirectory() as tmp:
            source, binary = Path(tmp) / "simrt.c", Path(tmp) / "simrt"
            source.write_text(harness, encoding="utf-8")
            built = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", "-fsanitize=address,undefined", str(source), "-o", str(binary)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_usbcon_early_panic_frame_and_single_writer(self) -> None:
        """Compile the series' panic writer with a bounded stack and re-enter it during output."""
        import shutil

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("A C compiler and git are required for the console test")
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            src = _series_source(work, "bsd/dev/sm8845_usbcon.c")
            start = src.index("void\nsm8845_usbcon_early_panic(")
            body = src[start:src.index("\n}", start) + 2]
            # The host has neither the hardware drain loop nor kernel frame addresses.
            body = body.replace('__asm__ volatile ("yield" ::: "memory");', '(void)0;')
            model = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define os_atomic_xchg(p, v, o) __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL)
#define VM_MIN_KERNEL_ADDRESS UINTPTR_MAX
#define VM_KERNEL_STRIP_PTR(lr) (lr)
#undef strlcpy
#define strlcpy(to, from, n) snprintf(to, n, "%s", from)
static uintptr_t kvtophys(uintptr_t fp) { (void)fp; return 0; }
static int proc_selfpid(void) { return 17; }
static void proc_selfname(char *p, int n) { snprintf(p, n, "console"); }
static void console_write_unbuffered(char c);
static int disableConsoleOutput = 1;
static struct { int state; } u;
enum { S_RUN = 1 };
static uint64_t now_us(void) { return 0; }
static int ring_pending(void) { return 0; }
""" + body + r"""
static char output[512];
static size_t used;
static void console_write_unbuffered(char c) {
    assert(used + 1 < sizeof(output));
    output[used++] = c;
    if (used == 1) sm8845_usbcon_early_panic("nested", NULL, 2);
}
static void report(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sm8845_usbcon_early_panic(fmt, &ap, 1);
    va_end(ap);
}
int main(void) {
    report("value %d", 42);
    report("second");
    assert(disableConsoleOutput == 0);
    assert(!strcmp(output, "\r\n=== EARLY PANIC caller=0x1 pid=17 comm=console: value 42 ===\r\n"));
    return 0;
}
"""
            unit = work / "panic.c"
            unit.write_text(model, encoding="utf-8")
            binary = work / "panic"
            result = subprocess.run(
                [cc, "-std=c11", "-O2", "-Wframe-larger-than=512", "-Werror", "-Wno-unknown-pragmas",
                 str(unit), "-o", str(binary)], capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_usbcon_poll_grid_same_source_host_behavior(self) -> None:
        """Run the wait of usbcon_thread() from patch 0070: 4 ms without the grid, common points with it."""
        import shutil

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available for the same-source usbcon test")
        patch = (XNU_DIR / "0070-opd2515-usbcon-poll-grid.patch").read_text(encoding="utf-8")
        added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++"))
        helper = added[added.index("static uint32_t usbcon_grid_ms;"):added.index("\t\tuint32_t grid =")]
        wait = added[added.index("\t\tuint32_t grid ="):]
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define NSEC_PER_MSEC 1000000ull
static uint64_t clock_us = 1000000u;
static uint64_t now_us(void) { return clock_us; }
static uint64_t mach_absolute_time(void) { return clock_us; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000u; }
@HELPER@
static uint32_t wait_ms(uint32_t n, uint32_t ms) {
    uint32_t moved = 0;
@WAIT@
    clock_us += ms * 1000u + 60u; /* a timer is never early */
    return ms;
}
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s\n", #c); return 1; } } while (0)
int main(void) {
    for (int i = 0; i < 2000; i++) CHECK(wait_ms(0, 4) == 4); /* the grid is not set */
    sm8845_usbcon_set_grid(32);
    (void)wait_ms(1, 1);
    uint64_t io = clock_us;
    while (clock_us - io < 1990000u) CHECK(wait_ms(0, 4) == 4); /* 2 s after the last traffic */
    (void)wait_ms(0, 4); (void)wait_ms(0, 4); (void)wait_ms(0, 4);
    for (int i = 0; i < 1000; i++) {
        uint32_t ms = wait_ms(0, 4);
        CHECK(ms >= 2 && ms <= 33 && (clock_us / 1000u) % 32u <= 1); /* late by the timers' delay only */
    }
    CHECK(wait_ms(0, 250) == 250); /* the pause of system sleep */
    CHECK(wait_ms(1, 1) == 1 && wait_ms(0, 4) == 4);
    sm8845_usbcon_set_grid(0);
    clock_us += 5000000u;
    CHECK(wait_ms(0, 4) == 4);
    sm8845_usbcon_set_grid(5000);
    CHECK(usbcon_grid_ms == 100);
    return 0;
}
'''.replace("@HELPER@", helper).replace("@WAIT@", wait)
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "grid.c"
            exe = Path(tmp) / "grid"
            src.write_text(harness, encoding="utf-8")
            res = subprocess.run([cc, "-std=c11", "-Wall", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", str(src), "-o", str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stderr)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, res.stdout)

    def test_usbcon_reconnect_backoff_same_source_host_behavior(self) -> None:
        """Run the self-heal block of usbcon_thread() as the patch series leaves it, on a simulated clock.

        Expected values: the first retries keep the 6 s and 8 s of patch 0016. A wall charger never sends a
        SETUP packet (USB 2.0, 9.3: only a host does), so the retries have to become rare there, but must not end.
        """
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the same-source usbcon test")

        source_path = "bsd/dev/sm8845_usbcon.c"
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(tmp_dir.parent)
            # The series creates this file, so it can be put together without the XNU sources.
            for name in _parse_series(SERIES_FILE):
                if f"+++ b/{source_path}" not in (XNU_DIR / name).read_text(encoding="utf-8"):
                    continue
                res = subprocess.run(
                    ["git", "apply", f"--include={source_path}", str(XNU_DIR / name)],
                    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(res.returncode, 0, f"{name}: {res.stderr}")
            source = (tmp_dir / source_path).read_text(encoding="utf-8")

            thread = source[source.index("\nusbcon_thread(__unused void *arg"):]
            locals_c = thread[thread.index("{") + 1:thread.index("\twhile (")]
            block = thread[thread.index("\t\t/* Auto soft-reconnect on sustained disconnect"):
                           thread.index("\t\tdelay_for_interval(ms, NSEC_PER_MSEC);")]
            manual = thread[thread.index("sreq == 3u) {") + len("sreq == 3u) {"):]
            manual = manual[:manual.index("\n\t\t}")]
            # The branch for S_HOST (system sleep, host mode, a new plug), without its reboot requests.
            host = thread[thread.index("\t\t\tuncfg_since = 0;"):thread.index("\t\t\tdelay_for_interval(20, NSEC_PER_MSEC);")]

            harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define os_atomic_load(p, order) (*(p))
#define DWC(reg) (reg)
#define DSTS 0u
#define S 1000000ull
static struct { uint32_t configured, setups; } u;
static uint64_t usbcon_quiet_until, clock_us, at[4096];
static uint32_t dsts, count, failed;
static uint64_t now_us(void) { return clock_us; }
static uint32_t rd(uint32_t reg) { (void)reg; return dsts; }
static void usbcon_soft_reconnect(const char *why) {
    (void)why;
    if (count < 4096u) at[count++] = clock_us;
    clock_us += 60000u; /* the detach time of the real one */
}
static int manual, host;
static void host_side(void);
static void run(uint64_t end) {
    memset(&u, 0, sizeof(u));
    clock_us = S; dsts = 0; count = 0; manual = 0; host = 0;
    @LOCALS@
    for (; clock_us < end; clock_us += 4000u) { /* the thread's idle step */
        host_side();
        if (host) {
            @HOST@
            continue;
        }
        if (manual) { /* sysctl kern.opd2515_usbcon_reconnect=1 */
            manual = 0;
            @MANUAL@
        }
        @BLOCK@
    }
}
static int scene;
static void host_side(void) {
    if (scene == 1) { u.configured = 1; dsts = (uint32_t)((clock_us / 125u) & 0x3fffu) << 3; } /* frames go on */
    if (scene == 2 && clock_us > 3600 * S) u.setups = 5; /* a host that gives up in the middle */
    if (scene == 3) { u.configured = 1; dsts = 3u << 18; } /* U3, the frame number stands still */
    if (scene == 4 && clock_us > 3600 * S && clock_us <= 3600 * S + 4000u) manual = 1;
    if (scene == 5) host = clock_us > 3600 * S && clock_us <= 3610 * S; /* asleep, then awake without a host */
}
#define CHECK(c) do { if (!(c)) { printf("FAIL scene %d: %s (count=%u)\n", scene, #c, count); failed = 1; } } while (0)
int main(void) {
    /* 0: one hour on a wall charger. */
    scene = 0; run(3601 * S);
    CHECK(count >= 4u && at[0] <= 8 * S);
    for (uint32_t i = 1; i < count; i++) {
        uint64_t gap = at[i] - at[i - 1];
        if (i < 4u) CHECK(gap >= 8 * S && gap < 9 * S);
        if (i > 1u) CHECK(gap + 100000u >= at[i - 1] - at[i - 2]);
        if (gap > 65 * S) CHECK(!"no attempt for more than 65 s");
    }
    if (count) CHECK(3601 * S - at[count - 1] <= 65 * S);
    CHECK(count <= 3600u / 60u + 12u);
    printf("wall charger, 1 h: %u reconnects\n", count);

    /* 1: a configured link in use is left alone. */
    scene = 1; run(600 * S);
    CHECK(count == 0u);

    /* 2: after an hour on the charger a host talks once, but never configures: quick attempts again, then rare ones. */
    scene = 2; run(7201 * S);
    uint32_t i = 0;
    while (i < count && at[i] <= 3600 * S) i++;
    CHECK(i + 3u < count && at[i] <= 3609 * S); /* not after the long pause that was running */
    if (i + 3u < count) CHECK(at[i + 3u] - at[i] < 27 * S);
    CHECK(count - i <= 3600u / 60u + 12u);

    /* 3: the suspended link keeps its own 8 s and 10 s. */
    scene = 3; run(100 * S);
    CHECK(count >= 8u && count <= 10u);

    /* 4: the sysctl after an hour on the charger: at once, and quick attempts after it. */
    scene = 4; run(3800 * S);
    for (i = 0; i < count && at[i] <= 3600 * S; i++) { }
    CHECK(i + 3u < count && at[i] <= 3601 * S);
    if (i + 3u < count) CHECK(at[i + 3u] - at[i] < 27 * S);

    /* 5: awake again after an hour on the charger: as after the start. */
    scene = 5; run(3700 * S);
    for (i = 0; i < count && at[i] <= 3600 * S; i++) { }
    CHECK(i + 3u < count && at[i] >= 3616 * S && at[i] <= 3617 * S);
    if (i + 3u < count) CHECK(at[i + 3u] - at[i] < 27 * S);
    return failed;
}
'''.replace("@LOCALS@", locals_c).replace("@MANUAL@", manual).replace("@BLOCK@", block).replace("@HOST@", host)
            c_file = tmp_dir / "usbcon_backoff.c"
            bin_file = tmp_dir / "usbcon_backoff"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", "-fsanitize=address,undefined", str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_usbcon_ecm_queue_same_source_host_behavior(self) -> None:
        """Run the CDC-ECM queue of sm8845_usbcon.c as the series leaves it against a model of the DWC3 and the host.

        The model and the expected values come from the DWC3 TRB fields (Linux drivers/usb/dwc3/core.h) and the frame
        rule of CDC ECM 1.2, 3.3.1; see tests/usbcon_ecmq_harness.c. With kern.opd2515.usbnet_depth=1 one frame goes
        each way per round, as before the queue; with 32 every frame arrives whole and in order at 32 per round.
        """
        import shutil

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc or not shutil.which("git"):
            self.skipTest("No C compiler or git available for the same-source usbcon test")
        source_path = "bsd/dev/sm8845_usbcon.c"

        def cut(text: str, start: str, end: str) -> str:
            self.assertIn(start, text)
            i = text.index(start)
            self.assertIn(end, text[i:])
            return text[i:text.index(end, i)]

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env["GIT_CEILING_DIRECTORIES"] = str(tmp_dir.parent)
            for name in _parse_series(SERIES_FILE):
                if f"+++ b/{source_path}" not in (XNU_DIR / name).read_text(encoding="utf-8"):
                    continue
                res = subprocess.run(
                    ["git", "apply", f"--include={source_path}", str(XNU_DIR / name)],
                    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(res.returncode, 0, f"{name}: {res.stderr}")
            src = (tmp_dir / source_path).read_text(encoding="utf-8")
            # The queue is on from boot at its largest depth; ecmq_depth_now() still answers 1 without its DMA area,
            # and the send ring's size follows that answer.
            self.assertIn("} ecmq = { .depth = ECMQ_MAX };", src)
            self.assertIn("return ecmq_depth_now() > 1u ? ECM_RING_SLOTS : ECM_RING_ONE;", src)
            self.assertLess(src.index("\necmq_depth_now(void)"), src.index("\necm_tx_places(void)"))

            parts = [
                cut(src, "#define ECM_RING_SLOTS", "\n#define EARLY_RING_BYTES"),
                cut(src, "static bool\nxfer_start(", "static void\narm_setup(void)"),
                cut(src, "/* ---- CDC-ECM queue (see ECMQ_MAX) ---- */", "static uint32_t\npump(void)"),
                cut(src, "static void\nbulk_complete(uint32_t phys)\n", "static uint32_t\ndispatch("),
                cut(src, "int sm8845_usbnet_active(void);", "void sm8845_usbnet_get_stats("),
                cut(src, "/* kern.opd2515.usbnet_depth:", "void sm8845_usbnet_get_queue("),
            ]
            pump_body = cut(src, "\t\tuint32_t depth = ecmq_depth_now();", "\t/* Wait for host DTR")
            harness = (RELEASE_ROOT / "tests" / "usbcon_ecmq_harness.c").read_text(encoding="utf-8")
            self.assertIn("/* @SOURCE@ */", harness)
            self.assertIn("/* @NET_PUMP@ */", harness)
            harness = harness.replace("/* @SOURCE@ */", "\n".join(parts)).replace("/* @NET_PUMP@ */", pump_body)
            c_file = tmp_dir / "usbcon_ecmq.c"
            bin_file = tmp_dir / "usbcon_ecmq"
            c_file.write_text(harness, encoding="utf-8")
            c_res = subprocess.run(
                [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-function",
                 "-Wno-unused-but-set-global", "-fsanitize=address,undefined", str(c_file), "-o", str(bin_file)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(c_res.returncode, 0, f"Compile failed:\n{c_res.stderr}")
            r_res = subprocess.run([str(bin_file)], capture_output=True, text=True, timeout=120)
            self.assertEqual(r_res.returncode, 0, f"Host test failed:\n{r_res.stdout}\n{r_res.stderr}")

    def test_bindfs_mkdir_of_an_existing_directory(self) -> None:
        """Compile bind_lookup from patch 0051 and make cryptexd's directories through it, as mkdir1at does."""
        import shutil

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available")
        patch_text = (XNU_DIR / "0051-opd2515-simulator-runtime.patch").read_text(encoding="utf-8")
        hunk = next((h for h in re.split(r"^@@ .*\n", patch_text, flags=re.M) if "\n bind_lookup(" in h), None)
        self.assertIsNotNone(hunk, "bind_lookup missing from 0051")
        assert hunk is not None
        after = "\n".join(line[1:] for line in hunk.splitlines() if line[:1] in ("+", " "))
        # The hunk ends after the lower lookup; the harness adds the unchanged tail, which wraps the lower vnode.
        body = after[after.index("static int\nbind_lookup("):]
        self.assertTrue(body.rstrip().endswith("vnode_put(ldvp);"), "0051 must carry bind_lookup up to its vnode_put(ldvp)")

        harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define EJUSTRETURN (-2)
#define WILLBEDIR 0x00080000
#define BINDFSDEBUG(...) do {} while (0)
enum { LOOKUP, CREATE, DELETE, RENAME };
struct mount { int unused; };
struct bind_mount { int unused; };
struct vnode { const char *name; struct vnode *child; int iocount; };
struct componentname { uint32_t cn_nameiop, cn_flags; const char *cn_nameptr; int cn_namelen; };
struct vnop_lookup_args { struct vnode *a_dvp, **a_vpp; struct componentname *a_cnp; void *a_context; };
uint32_t opd2515_simrt;
static struct mount mount;
static struct bind_mount bind_mount;
static int lower_error, lower_lookups;
static struct mount *vnode_mount(struct vnode *vp) { (void)vp; return &mount; }
static struct bind_mount *MOUNTTOBINDMOUNT(struct mount *mp) { (void)mp; return &bind_mount; }
static struct vnode *BINDVPTOLOWERVP(struct vnode *vp) { return vp; }
static bool vnode_isvroot(struct vnode *vp) { (void)vp; return true; }
static struct vnode *vnode_parent(struct vnode *vp) { (void)vp; return NULL; }
static int vnode_get(struct vnode *vp) { vp->iocount++; return 0; }
static int vnode_getwithref(struct vnode *vp) { vp->iocount++; return 0; }
static void vnode_put(struct vnode *vp) { vp->iocount--; }
/* A writable lower volume: asked for a create, it would prepare one (EJUSTRETURN). */
static int VNOP_LOOKUP(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp, void *ctx) {
    (void)ctx;
    lower_lookups++;
    if (lower_error) return lower_error;
    if (dvp->child && !strcmp(dvp->child->name, cnp->cn_nameptr)) { *vpp = dvp->child; dvp->child->iocount++; return 0; }
    return cnp->cn_nameiop == LOOKUP ? ENOENT : EJUSTRETURN;
}
BODY
    (void)bind_mp;
    if (error == 0) { *ap->a_vpp = lvp; }
    return error;
}
/* The lookup of a path's last component, then mkdir1at's answer for a vnode that is there. */
static int lookup(struct vnode *dvp, const char *name, uint32_t op, uint32_t flags) {
    struct vnode *vp = NULL;
    struct componentname cn = {op, flags, name, (int)strlen(name)};
    struct vnop_lookup_args args = {dvp, &vp, &cn, NULL};
    int error = bind_lookup(&args);
    assert(cn.cn_nameiop == op && cn.cn_flags == flags);
    assert((error == 0) == (vp != NULL));
    if (vp) { vnode_put(vp); error = op == CREATE ? EEXIST : 0; }
    return error;
}
static int mkdir_in(struct vnode *dvp, const char *name) { return lookup(dvp, name, CREATE, WILLBEDIR); }
int main(void) {
    struct vnode cryptexes = {"Cryptexes", NULL, 0};
    struct vnode state = {"com.apple.security.cryptexd", &cryptexes, 0};
    struct vnode preboot = {"preboot", &state, 0};

    opd2515_simrt = 0;
    assert(mkdir_in(&preboot, state.name) == EROFS && lower_lookups == 0);
    assert(lookup(&preboot, state.name, LOOKUP, 0) == 0);

    opd2515_simrt = 1;
    assert(mkdir_in(&preboot, state.name) == EEXIST);
    assert(mkdir_in(&state, cryptexes.name) == EEXIST);
    assert(mkdir_in(&preboot, ".") == EEXIST);
    assert(mkdir_in(&preboot, "missing") == EROFS);
    assert(lookup(&preboot, "missing", LOOKUP, 0) == ENOENT);
    lower_error = EIO;
    assert(mkdir_in(&preboot, state.name) == EIO);
    lower_error = 0;

    /* Nothing else that changes the volume gets past the check. */
    lower_lookups = 0;
    assert(lookup(&preboot, state.name, CREATE, 0) == EROFS);
    assert(lookup(&preboot, state.name, DELETE, 0) == EROFS && lookup(&preboot, state.name, DELETE, WILLBEDIR) == EROFS);
    assert(lookup(&preboot, state.name, RENAME, 0) == EROFS && lookup(&preboot, state.name, RENAME, WILLBEDIR) == EROFS);
    assert(lower_lookups == 0);
    assert(preboot.iocount == 0 && state.iocount == 0 && cryptexes.iocount == 0);
    return 0;
}
'''.replace("BODY", body)
        with tempfile.TemporaryDirectory() as tmp:
            source, binary = Path(tmp) / "bindfs.c", Path(tmp) / "bindfs"
            source.write_text(harness, encoding="utf-8")
            built = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", "-fsanitize=address,undefined", str(source), "-o", str(binary)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def _run_c(self, source: str) -> None:
        import shutil
        import tempfile

        cc = shutil.which("clang") or shutil.which("cc")
        if not cc:
            self.skipTest("No C compiler available")
        with tempfile.TemporaryDirectory() as tmp:
            c_file, binary = Path(tmp) / "t.c", Path(tmp) / "t"
            c_file.write_text(source, encoding="utf-8")
            built = subprocess.run(
                [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", "-Wno-unused-function", "-fsanitize=address,undefined",
                 str(c_file), "-o", str(binary)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_idle_state_is_taken_away_after_failures_in_a_row(self) -> None:
        """Run opd2515_psci_idle_wfi() as patches 0014 and 0060 leave it, with a scripted firmware."""
        code = _patch_hunks("0014-opd2515-psci-cpu-idle.patch")[-1][1]
        code = code[code.index("#define OPD_PSCI_CPUS"):]
        for before, after in _patch_hunks("0060-opd2515-idle-failures-in-a-row.patch"):
            self.assertEqual(code.count(before), 1, before)
            code = code.replace(before, after)
        code, n = re.subn(
            r"(?ms)^static int32_t\nopd_psci_smc\(.*?^}\n",
            "static int32_t opd_psci_smc(uint64_t fn, uint64_t arg) { return firmware(fn, arg); }\n", code,
        )
        self.assertEqual(n, 1)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#define __builtin_arm_rsr64(name) 0ull
#define __builtin_arm_wfi() do {} while (0)
static uint64_t ticks = 1000;
static uint64_t mach_absolute_time(void) { return ticks++; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
static int32_t c4_answer, cl5_answer;
static int32_t firmware(uint64_t fn, uint64_t arg) {
    assert(fn == 0xc4000001u);
    return arg == 0x01000054u ? cl5_answer : c4_answer;
}
""" + code + r"""
static void enter(unsigned cpu, int32_t answer, unsigned times) {
    c4_answer = answer;
    while (times--) opd2515_psci_idle_wfi(cpu, ticks + 100000000ull);
}
static uint64_t fails(void) {
    uint64_t n = 0;
    opd2515_psci_idle_get_stats(0, 0, 0, 0, 0, 0, 0, 0, &n, 0, 0, 0);
    return n;
}
int main(void) {
    /* 70 failures, never eight in a row: the state stays. The total is still reported. */
    assert(opd2515_psci_idle_set_mode(1) == 0);
    for (int i = 0; i < 10; i++) { enter(0, -2, 7); enter(0, 0, 1); }
    assert(opd2515_psci_idle_get_mode() == 1 && fails() == 70);
    /* Two cores do not add up. */
    enter(1, -2, 7); enter(2, -2, 7);
    assert(opd2515_psci_idle_get_mode() == 1);
    enter(1, -2, 1);
    assert(opd2515_psci_idle_get_mode() == 0);
    /* Setting the mode starts over. */
    assert(opd2515_psci_idle_set_mode(1) == 0 && fails() == 0);
    enter(2, -2, 7);
    assert(opd2515_psci_idle_get_mode() == 1);
    enter(2, -2, 1);
    assert(opd2515_psci_idle_get_mode() == 0);

    /* The cluster state always fails and C4 works in between: the cluster state goes, C4 stays. */
    assert(opd2515_psci_idle_set_mode(1) == 0);
    opd_psci_osi_enabled = 1;
    opd_psci_mode = 2;
    opd_psci_cl_mask[0] = 0x3f;
    for (unsigned i = 0; i < 8; i++) opd_psci_next_pop[i] = ~0ull;
    cl5_answer = -2;
    for (int i = 0; i < 8; i++) {
        assert(opd2515_psci_idle_get_mode() == 2);
        opd_psci_idle_mask = 0;
        enter(0, 0, 1);
        opd_psci_idle_mask = 0x3e;
        enter(0, 0, 1);
    }
    assert(opd2515_psci_idle_get_mode() == 1 && fails() == 8);
    enter(0, -2, 7);
    assert(opd2515_psci_idle_get_mode() == 1);
    /* PSCI_DENIED falls back to C4 and is no failure. */
    assert(opd2515_psci_idle_set_mode(1) == 0);
    opd_psci_mode = 2;
    cl5_answer = -3;
    for (int i = 0; i < 20; i++) { opd_psci_idle_mask = 0x3e; enter(0, 0, 1); }
    assert(opd2515_psci_idle_get_mode() == 2 && fails() == 0);
    return 0;
}
""")

    def test_compressor_reserve_after_the_boot_calls(self) -> None:
        """Run the reserve code before and after patch 0061 with the calls of a boot, then ask when swapping starts."""
        hunks = _patch_hunks("0061-opd2515-compressor-reserve-2mb.patch")
        self.assertEqual(len(hunks), 4)
        # (reserve, first free count that does not start swapping) in 4 KB pages
        for side, reserve, swap in ((0, 904, 648), (1, 1288, 1032)):
            condition, limits, add, init = (hunk[side] for hunk in hunks)
            limits = "".join(re.findall(r"#define COMPRESSOR_FREE_RESERVED_.*\n", limits.split("#else")[1]))
            condition = condition[condition.index("if (vm_page_free_count"):condition.index("{")]
            add = add[:add.index("\t} else {\n\t\tif")]
            init = init[init.index("*/\n", init.index("free_target")) + 3:init.index("\t}\n", init.index("(0);")) + 3]
            self._run_c(limits + r"""
#include <assert.h>
#include <stdbool.h>
#define VM_PAGE_FREE_RESERVED(n) ((unsigned)(6 * 128UL) + (n))
static const unsigned int free_reserved_limit = 1700 * 4;
static const unsigned int processor_count = 8;
static unsigned int vm_page_free_reserved, vm_page_free_count;
static void vm_page_free_reserve(int pages) {
""" + add + r"""}
static void vm_pageout(void) {
""" + init + r"""}
static bool swaps(unsigned int free_pages) {
    vm_page_free_count = free_pages;
    """ + condition + r""" return true;
    return false;
}
int main(void) {
    vm_page_free_reserve(2);                                 /* thread_call_daemon() */
    for (int i = 0; i < 3; i++) vm_page_free_reserve(1);     /* memorystatus_thread_init() */
    vm_pageout();
""" + f"    assert(vm_page_free_reserved == {reserve});\n    assert(swaps({swap} - 1) && !swaps({swap}));\n" + r"""    return 0;
}
""")
        # 128 pages of 16 KB on an Apple Silicon Mac
        self.assertIn(f"COMPRESSOR_FREE_RESERVED_LIMIT          {128 * 16384 // 4096} ", hunks[1][1])

    def test_work_interval_gives_its_thread_group_back(self) -> None:
        ((before, after),) = _patch_hunks("0062-opd2515-work-interval-thread-group.patch")
        self.assertNotIn("thread_group_release", before)
        body = after[after.index("#if CONFIG_THREAD_GROUPS"):after.index("}\n", after.index("kfree_type("))]
        self._run_c(r"""
#include <assert.h>
#include <stddef.h>
#define CONFIG_THREAD_GROUPS 1
struct thread_group { int refs; };
struct work_interval { struct thread_group *wi_group; };
static int freed;
static void thread_group_release(struct thread_group *tg) { assert(!freed); tg->refs--; }
#define kfree_type(type, p) do { (void)sizeof(type); (void)(p); freed++; } while (0)
static void dispose(struct work_interval *work_interval) {
""" + body + r"""}
int main(void) {
    struct thread_group tg = {2};
    struct work_interval with = {&tg}, without = {NULL};
    dispose(&with);
    assert(tg.refs == 1 && freed == 1);
    freed = 0;
    dispose(&without); /* a group that waits for its workload ID was never made */
    assert(tg.refs == 1 && freed == 1);
    return 0;
}
""")

    def test_late_power_clients_are_named_on_the_console(self) -> None:
        hunks = _patch_hunks("0063-opd2515-sleep-late-clients.patch")
        added = [line for before, after in hunks for line in after.splitlines() if line not in before.splitlines()]
        self.assertEqual(sum("sm8845_usbcon_printf(\"" in line for line in added), 2)
        joined = "\n".join(after for _, after in hunks)
        # Each line follows the kernel's own report of the same timeout; the second one is the root domain branch.
        self.assertRegex(joined, r'PM_ERROR\("PM notification timeout \(pid %d, %s\)\\n", pid, name\);\n\s+sm8845_usbcon_printf\([^;]*pid, name\);')
        self.assertRegex(joined, r"getNotificationClientName\(object\)\);\n\s+sm8845_usbcon_printf\([^;]*getNotificationClientName\(object\)\);\n\s+} else {")

    def test_slide_pages_are_read_in_one_request(self) -> None:
        """Compile the bounds that both pagers put into a fault. vm_object_cluster_size() reads the missing pages next to the
        fault that lie inside the bounds, so the bounds decide how many requests a 16 KiB page takes."""
        patch = (XNU_DIR / "0064-opd2515-slide-pages-in-one-read.patch").read_text(encoding="utf-8")
        self.assertIn('TUNABLE_WRITEABLE(int, opd_slide_run, "opd_slide_run", 0);', patch)
        self.assertNotIn("opd_slide_run", (BOARD_DIR / "board.toml").read_text(encoding="utf-8"))
        blocks = re.findall(r"^ \tlocal_fault = \*fault_info;\n(?:[ +].*\n)*?\+\t}\n", patch, re.M)
        self.assertEqual(len(blocks), 2)
        after = ["".join(line[1:] + "\n" for line in block.splitlines()) for block in blocks]
        self.assertEqual(after[0], after[1])
        # dyld needs the whole fixup page, the shared cache the parts from the walked one up to the wanted one.
        self.assertIn("+\t\t\t\t    base_off, base_off + mwli_page_size,\n", patch)
        self.assertIn("shared_region_pager_peek(pager, walked, walked, slide_page + (vm_object_offset_t)part * PAGE_SIZE,", patch)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define PAGE_SIZE 4096ull
#define VM_BEHAVIOR_DEFAULT 0
#define VM_BEHAVIOR_RANDOM 1
typedef uint64_t vm_object_offset_t;
typedef uint64_t vm_size_t;
struct vm_object_fault_info { vm_object_offset_t lo_offset, hi_offset; vm_size_t cluster_size; int behavior, other; };
static int opd_slide_run;
static struct vm_object_fault_info bounds(vm_object_offset_t backing_offset, vm_object_offset_t run_start, vm_object_offset_t run_end) {
    struct vm_object_fault_info given = {0, 1ull << 40, PAGE_SIZE, VM_BEHAVIOR_RANDOM, 7}, *fault_info = &given, local_fault;
""" + after[0] + r"""
    assert(local_fault.other == 7);
    return local_fault;
}
static int reads;
static void peek(unsigned char *in_memory, uint64_t page, uint64_t start, uint64_t end) {
    struct vm_object_fault_info f = bounds(page * PAGE_SIZE, start * PAGE_SIZE, end * PAGE_SIZE);
    if (!opd_slide_run) {
        assert(f.lo_offset == page * PAGE_SIZE && f.hi_offset == f.lo_offset + PAGE_SIZE);
        assert(f.cluster_size == PAGE_SIZE && f.behavior == VM_BEHAVIOR_RANDOM);
    } else {
        assert(f.cluster_size == (end - start) * PAGE_SIZE && f.behavior == VM_BEHAVIOR_DEFAULT);
    }
    if (in_memory[page]) return;
    reads++;
    in_memory[page] = 1;
    for (uint64_t p = page; p-- > f.lo_offset / PAGE_SIZE && !in_memory[p]; ) in_memory[p] = 1;
    for (uint64_t p = page + 1; p < f.hi_offset / PAGE_SIZE && !in_memory[p]; p++) in_memory[p] = 1;
}
int main(void) {
    static const int dyld[2][4] = {{3, 3, 3, 3}, {1, 2, 2, 1}}, cache[2][4] = {{0, 1, 2, 3}, {0, 1, 1, 1}};
    for (opd_slide_run = 0; opd_slide_run < 2; opd_slide_run++) {
        for (unsigned part = 0; part < 4; part++) {
            unsigned char m[12] = {0};
            m[4 + part] = 1;
            reads = 0;
            for (unsigned i = 0; i < 4; i++) if (i != part) peek(m, 4 + i, 4, 8);
            assert(reads == dyld[opd_slide_run][part]);
            assert(!memcmp(m, "\0\0\0\0\1\1\1\1\0\0\0\0", 12));
            memset(m, 0, sizeof(m));
            m[4 + part] = 1;
            reads = 0;
            for (unsigned known = 0; known < part; known++) peek(m, 4 + known, 4 + known, 4 + part);
            assert(reads == cache[opd_slide_run][part]);
            for (unsigned i = 0; i < 12; i++) assert(m[i] == (i >= 4 && i <= 4 + part));
        }
    }
    return 0;
}
""")

    def test_user_maps_have_16k_pages(self) -> None:
        """0074 takes out the 4 KiB lines of native-4k-user-abi.patch (UniXNU) and leaves Apple's 16 KiB lines in their place."""
        guard = "#if !defined(APPLE_ARM64_ARCH_FAMILY) && !__ARM_16K_PG__\n"
        patch = (XNU_DIR / "0074-opd2515-vm-64bit-user-16k-pages.patch").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), [
            "bsd/kern/mach_loader.c", "osfmk/arm/arm_init.c", "osfmk/arm/commpage/commpage.c", "osfmk/vm/vm_shared_region.c",
        ])
        self.assertNotRegex(patch, r"^\+(?!\+\+ )", "0074 only removes lines")
        hunks = _patch_hunks("0074-opd2515-vm-64bit-user-16k-pages.patch")
        self.assertEqual(len(hunks), 4)
        for before, after in hunks:
            self.assertEqual(before.count(guard), 1)
            self.assertNotIn(guard, after)
            removed = [line for line in before.splitlines() if line not in after.splitlines()]
            self.assertTrue(any("FOURK_PAGE_SHIFT" in line or "= ARM_PGSHIFT;" in line for line in removed), removed)
        joined = "".join(after for _, after in hunks)
        self.assertIn("\t\t/* enforce 16KB alignment of VM map entries */\n\t\tvm_map_pageshift = SIXTEENK_PAGE_SHIFT;\n\t} else {", joined)
        self.assertIn("\t\t/* 32-bit apps always see 16KB page size */\n\t\tpage_shift_user32 = PAGE_MAX_SHIFT;\n", joined)
        self.assertEqual(joined.count("_COMM_PAGE_USER_PAGE_SHIFT_64"), 2)
        self.assertEqual(joined.count("(uint8_t) SIXTEENK_PAGE_SHIFT;"), 2)
        self.assertIn("\t\t\tif (is_64bit ||\n\t\t\t    page_shift_user32 == SIXTEENK_PAGE_SHIFT) {", joined)
        # The kernel's own page size stays 4 KiB: PAGE_SHIFT_CONST is left to native-4k-user-abi.patch.
        self.assertNotIn("PAGE_SHIFT_CONST", patch[patch.index("\ndiff --git"):])
        # With 16 KiB maps no patch adds a 16 KiB mask to the placements or the slides of a 4 KiB map.
        for name in _parse_series(SERIES_FILE):
            text = (XNU_DIR / name).read_text(encoding="utf-8")
            self.assertNotRegex(text, r"^\+.*SIXTEENK_PAGE_(?:MASK|SHIFT)", name)

    def test_user_mapped_kernel_buffers_span_whole_16k_pages(self) -> None:
        """A buffer of wired kernel memory in 4 KiB pages mapped into a 16 KiB map is mapped up to the next 16 KiB
        (vm_map_copy_adjust_to_target), and a touch past the buffer fails (0076), which kills the process that maps it.
        Every buffer a user client hands out spans whole 16 KiB."""
        package = BOARD_DIR / "package"
        agx = (package / "Opd2515AgxAccelerator.cpp").read_text(encoding="utf-8")
        stat = agx[agx.index("agx_stat_page(void)\n{"):]
        self.assertRegex(stat[:stat.index("\n}\n")], r"kIOMemoryKernelUserShared, PAGE_MAX_SIZE, PAGE_SIZE\);")
        audio = (package / "Opd2515AudioDevice.cpp").read_text(encoding="utf-8")
        self.assertIn("statusMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kShared, PAGE_MAX_SIZE,", audio)
        self.assertIn("ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kShared, kRingFrames * 2u * channels(),", audio)
        periods, period = map(int, re.search(r"kRingFrames\s*=\s*(\d+)u\s*\*\s*(\d+)u", audio).groups())
        frames = periods * period
        for name in ("kChannels", "kMicChannels"):
            channels = int(re.search(rf"\b{name}\s*=\s*(\d+)u", audio).group(1))
            ring_pages = -(-frames * 2 * channels // 4096) * 4096
            self.assertEqual(ring_pages % 16384, 0, name)
        awdl = (package / "Opd2515WifiAwdlIoucRing.h").read_text(encoding="utf-8")
        for name in ("OPD_AWDL_IOUC_RING_BYTES", "OPD_AWDL_IOUC_STATE_BYTES"):
            self.assertEqual(int(re.search(rf"#define {name}\s+(\d+)u", awdl).group(1)) % 16384, 0, name)
        camera = (package / "Opd2515Camera.cpp").read_text(encoding="utf-8")
        self.assertIn("(kCamShmTotalBytes + PAGE_MAX_MASK) & ~static_cast<uint32_t>(PAGE_MAX_MASK),", camera)

    def test_fault_locks_one_kernel_page(self) -> None:
        """A fault in a 16 KiB map on the 4 KiB kernel locks from the touched 4 KiB page to at most the end of its 16 KiB page.
        Behind that page may be the next slot of guarded objects; a lock that reaches into it kills the process."""
        ((before, after),) = _patch_hunks("0073-opd2515-vm-fault-lock-one-kernel-page.patch")
        def end_of(text: str) -> str:
            return re.search(r"\n\t+ *(vaddr \+ [^,]+), flags\);", text).group(1).replace("VM_MAP_PAGE_SIZE(tmp_map)", "map_page")
        self.assertEqual(end_of(after), "vaddr + fault_page_mask + 1")
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
static uint64_t lock_end(uint64_t vaddr, uint64_t fault_page_mask, uint64_t map_page) { (void)map_page; return @NEW@; }
static uint64_t old_end(uint64_t vaddr, uint64_t fault_page_mask, uint64_t map_page) { (void)fault_page_mask; return @OLD@; }
int main(void) {
    const uint64_t slot = 0x140004000ull, kernel_page = 4096;
    int old_reaches_out = 0;
    for (uint64_t map_page = 4096; map_page <= 16384; map_page *= 4) {
        const uint64_t fault_page = map_page < kernel_page ? map_page : kernel_page;   /* MIN(VM_MAP_PAGE_MASK, PAGE_MASK) + 1 */
        for (uint64_t address = slot; address < slot + map_page; address += 1024) {
            const uint64_t vaddr = address & ~(fault_page - 1);
            const uint64_t end = lock_end(vaddr, fault_page - 1, map_page);
            assert(end >= vaddr + fault_page);
            assert(end <= slot + map_page);
            old_reaches_out += old_end(vaddr, fault_page - 1, map_page) > slot + map_page;
        }
    }
    assert(old_reaches_out == 12);   /* 16 KiB map: the faults in the last three 4 KiB pages, four addresses each */
    return 0;
}
""".replace("@NEW@", end_of(after)).replace("@OLD@", end_of(before)))

    def test_named_entry_object_spans_whole_16k(self) -> None:
        """An anonymous object made for a named entry (pageable IOBufferMemoryDescriptors such as IOSurface's) spans
        whole 16 KiB, so its mapping into a 16 KiB map stays inside it, while the caller gets back the size it asked for
        (IOKit's memoryReferenceCreate panics on a larger one). WindowServer's 0xc6000-byte surface is the case seen."""
        hunks = _patch_hunks("0075-opd2515-vm-named-entry-object-whole-16k.patch")
        before = "".join(b for b, _ in hunks)
        after = "".join(a for _, a in hunks)
        def object_size(text: str) -> str:
            arg = re.search(r"\n\tobject = vm_object_allocate\((\w+), vm_map_maybe_serial_id\(target_map\)\);", text).group(1)
            if arg == "map_size":
                return "map_size"
            return re.search(rf"\n\t{arg} = ([^;]+);", text).group(1)
        self.assertEqual(object_size(before), "map_size")
        self.assertIn("\t\tobject,\n\t\t0,\n\t\tobj_size,\n\t\t(protections & VM_PROT_ALL));\n", after)
        self.assertIn("\tuser_entry->size = obj_size;\n", after)
        self.assertIn("\t*size_u = vm_sanitize_wrap_size(map_size);\n", after)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#define PAGE_MASK 0xfffull
#define PAGE_MAX_MASK 0x3fffull
#define vm_map_round_page(x, pgmask) (((uint64_t)(x) + (pgmask)) & ~(uint64_t)(pgmask))
static uint64_t object_size(uint64_t map_size) { return @NEW@; }
static uint64_t old_object_size(uint64_t map_size) { return @OLD@; }
int main(void) {
    int old_past_end = 0;
    for (uint64_t capacity = 1; capacity <= 0x100000; capacity += 0x3ff) {
        const uint64_t map_size = vm_map_round_page(capacity, PAGE_MASK);       /* IOKit passes no map: kernel pages */
        const uint64_t obj = object_size(map_size), entry = obj, returned = map_size;
        assert(returned <= entry);                                              /* memoryReferenceCreate: actualSize */
        assert(vm_map_round_page(returned, PAGE_MAX_MASK) <= obj);              /* the 16 KiB mapping */
        assert(obj - map_size <= PAGE_MAX_MASK - PAGE_MASK);
        if (!(map_size & PAGE_MAX_MASK)) assert(obj == map_size);               /* a 64-bit process asks in 16 KiB */
        old_past_end += vm_map_round_page(returned, PAGE_MAX_MASK) > old_object_size(map_size);
    }
    assert(object_size(0xc6000) == 0xc8000 && old_object_size(0xc6000) == 0xc6000);
    assert(old_past_end > 0);
    return 0;
}
""".replace("@NEW@", object_size(after)).replace("@OLD@", object_size(before)))

    def test_fault_past_object_end_fails(self) -> None:
        """A mapping in a 16 KiB map that reaches past the end of a 4 KiB-rounded anonymous object (wired kernel memory
        shared with a process) gets an error there: SIGBUS for the process, a failed prepare() for IOKit, a failed wiring.
        No page is put past the end of the object (vm_page_insert_internal panics on one)."""
        name = "0076-opd2515-vm-fault-past-object-end-fails.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), ["osfmk/vm/vm_fault.c"])
        hunks = _patch_hunks(name)
        guard = "\tif (object->internal && offset >= object->vo_size) {\n"
        page = next(a for b, a in hunks if "\taccess_required = fault_type;\n" in b)
        block = page[page.index(guard):]
        block = block[:block.index("\n\t}\n")]
        self.assertIn("\t\tvm_fault_cleanup(object, first_m);\n\t\tthread_interrupt_level(interruptible_state);\n", block)
        self.assertIn("\t\t\t*error_code = KERN_MEMORY_ERROR;\n", block)   # vm_object_iopl_request leaves its error_code unset
        self.assertTrue(block.rstrip().endswith("return VM_FAULT_MEMORY_ERROR;"), block)
        internal = next(a for b, a in hunks if "\tpmap = real_map->pmap;\n" in b)
        block = internal[internal.index(guard):]
        self.assertLess(internal.index("\t\tgoto done;\n\t}\n"), internal.index(guard))
        self.assertTrue(block.startswith(guard))
        block = block[:block.index("\n\t}\n")]
        self.assertTrue(block.rstrip().endswith("vm_fault_unlock_ctx(ctx, vml_ctx_for_vaddr);\n\t\tkr = KERN_MEMORY_ERROR;\n\t\tgoto done;"), block)
        self.assertLess(internal.index(guard), internal.index("\tpmap = real_map->pmap;\n"))
        wire = next(a for b, a in hunks if "__vm_fault_wire_object_offset_oob_panic(map, object," in b)
        self.assertIn("\t\t\tvm_object_unlock(object);\n\t\t\tvm_fault_unwire_object_pages(map, object, start_offset, wire_size - amount_left);\n"
                      "\t\t\treturn KERN_MEMORY_ERROR;\n", wire)
        self.assertNotIn("__vm_fault_wire_object_offset_oob_panic", "".join(a for _, a in hunks))
        condition = re.search(r"\tif \((object->internal && offset >= object->vo_size)\) \{", guard).group(1)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
struct vm_object { int internal; uint64_t vo_size; };
static int fails(const struct vm_object *object, uint64_t offset) { return @COND@; }
int main(void) {
    /* wired kernel memory of one 4 KiB page, mapped in a 16 KiB map: its first page faults in, the other three fail */
    const struct vm_object kmem = {1, 0x1000}, file = {0, 0x1000}, surface = {1, 0xc8000};
    int failed = 0;
    for (uint64_t offset = 0; offset < 0x4000; offset += 0x1000) failed += fails(&kmem, offset);
    assert(failed == 3 && !fails(&kmem, 0));
    assert(!fails(&file, 0x3000));                       /* a pager-backed object answers past its end itself */
    for (uint64_t offset = 0; offset < 0xc8000; offset += 0x1000) assert(!fails(&surface, offset));   /* 0075 */
    return 0;
}
""".replace("@COND@", condition))

    def test_iopl_empty_fast_path_takes_the_size_asked_for(self) -> None:
        """prepare() of a pageable IOBufferMemoryDescriptor wires the size it asked for, which ends inside the last 16 KiB
        of its object (0075). The fast path for an empty object takes that size and fills only [0, size); the path for a
        fully resident object still needs the whole object; other requests keep the per-page path."""
        hunk = next(a for b, a in _patch_hunks("0075-opd2515-vm-named-entry-object-whole-16k.patch")
                    if "fast_path_full_req = TRUE;" in b)
        def condition(text: str, start: str, end: str) -> str:
            body = text[text.index(start) + len(start):]
            return " ".join(body[:body.index(end)].split())
        self.assertTrue(hunk.startswith("\t    object->purgable != VM_PURGABLE_VOLATILE &&\n"), hunk)
        outer = "!(cntrl_flags & (UPL_NEED_32BIT_ADDR | UPL_BLOCK_ACCESS)) && " + condition(hunk, "", ") {\n")
        full = condition(hunk, "\t\tif (", ") {\n")
        empty = condition(hunk, "\t\t} else if (", ") {\n")
        self.assertIn("size <= object->vo_size", outer)
        self.assertIn("size == object->vo_size", full)
        self._run_c(r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#define PAGE_MAX_SIZE 0x4000ull
#define VM_PURGABLE_VOLATILE 1
#define VM_PURGABLE_EMPTY 2
#define UPL_NEED_32BIT_ADDR 1
#define UPL_BLOCK_ACCESS 2
struct vm_object { int purgable; void *vo_copy, *shadow, *pager; uint64_t vo_size; unsigned resident_page_count; };
enum { SLOW, FULL_PATH, EMPTY_PATH };
static int path(const struct vm_object *object, uint64_t offset, uint32_t size, unsigned cntrl_flags) {
    const unsigned size_in_pages = size >> 12;
    if (@OUTER@) {
        if (@FULL@) return FULL_PATH;
        if (@EMPTY@) return EMPTY_PATH;
    }
    return SLOW;
}
int main(void) {
    struct vm_object surface = {0, 0, 0, 0, 0xc8000, 0};            /* 0xc6000 asked for, 0xc8000 made */
    assert(path(&surface, 0, 0xc6000, 0) == EMPTY_PATH);
    assert(path(&surface, 0, 0xc8000, 0) == EMPTY_PATH);
    assert(path(&surface, 0, 0xc4000, 0) == SLOW);                   /* not the whole buffer */
    assert(path(&surface, 0x1000, 0xc6000, 0) == SLOW);
    assert(path(&surface, 0, 0xc6000, UPL_BLOCK_ACCESS) == SLOW);
    surface.resident_page_count = 0xc6000 >> 12;
    assert(path(&surface, 0, 0xc6000, 0) == SLOW);                   /* resident, not the whole object */
    surface.resident_page_count = 0xc8000 >> 12;
    assert(path(&surface, 0, 0xc8000, 0) == FULL_PATH);
    struct vm_object kernel4k = {0, 0, 0, 0, 0xc6000, 0};           /* objects sized in 4 KiB keep their paths */
    assert(path(&kernel4k, 0, 0xc6000, 0) == EMPTY_PATH);
    kernel4k.resident_page_count = 0xc6000 >> 12;
    assert(path(&kernel4k, 0, 0xc6000, 0) == FULL_PATH);
    struct vm_object paged = {0, 0, 0, (void *)1, 0xc8000, 0};
    assert(path(&paged, 0, 0xc6000, 0) == SLOW);
    struct vm_object big = {0, 0, 0, 0, 0xc6000, 0};
    assert(path(&big, 0, 0xc8000, 0) == SLOW);                      /* never past the object */
    return 0;
}
""".replace("@OUTER@", outer).replace("@FULL@", full).replace("@EMPTY@", empty))

    def test_device_block_map_ends_with_pager_range(self) -> None:
        """A physical IOMemoryDescriptor is mapped through a device pager sized in 4 KiB pages; its entry in a 16 KiB
        map reaches up to the end of the map page. A fault on a physically contiguous range maps a block, which ends with
        the pager's range and never takes in the physical pages after it. The faulting page is always in the block."""
        name = "0077-opd2515-vm-device-block-map-ends-with-pager.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M),
                         ["osfmk/vm/device_vm.c", "osfmk/vm/vm_fault.c", "osfmk/vm/vm_protos_internal.h"])
        hunks = _patch_hunks(name)
        helper = next(a for _, a in hunks if "device_pager_bytes_from(memory_object_t mem_obj" in a)
        helper = helper[helper.index("memory_object_size_t\ndevice_pager_bytes_from("):]
        self.assertIn("mem_obj->mo_pager_ops != &device_pager_ops", helper)
        fault = next(a for b, a in hunks if "hdelta = entry->vme_end - laddr;" in b)
        clip = fault[fault.index("\t\tif (object->pager_created) {\n"):]
        clip = clip[:clip.index("\n\t\t}\n") + 4]
        self.assertLess(fault.index("hdelta = entry->vme_end - laddr;"), fault.index(clip))
        self.assertIn("object->paging_offset + VME_OFFSET(entry) + (laddr - entry->vme_start)", clip)
        self.assertIn("\t\t\t\tkr = KERN_MEMORY_ERROR;\n\t\t\t\tgoto cleanup;\n", clip)
        self.assertIn("extern memory_object_size_t device_pager_bytes_from(memory_object_t mem_obj, "
                      "memory_object_offset_t offset);", "".join(a for _, a in hunks))
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
typedef uint64_t memory_object_size_t, memory_object_offset_t, vm_map_offset_t;
struct memory_object_pager_ops { int unused; };
static const struct memory_object_pager_ops device_pager_ops = {0}, vnode_pager_ops = {0};
struct memory_object { const struct memory_object_pager_ops *mo_pager_ops; };
typedef struct memory_object *memory_object_t;
typedef struct device_pager { struct memory_object dev_pgr_hdr; uint64_t size; } *device_pager_t;
#define MEMORY_OBJECT_NULL ((memory_object_t)0)
@HELPER@
struct vm_object { int pager_created; memory_object_t pager; uint64_t paging_offset; };
struct vm_map_entry { vm_map_offset_t vme_start, vme_end, offset; };
#define VME_OFFSET(e) ((e)->offset)
#define KERN_SUCCESS 0
#define KERN_MEMORY_ERROR 10
/* the bounds of the block vm_fault_internal maps for a fault at laddr */
static int block(const struct vm_object *object, const struct vm_map_entry *entry, vm_map_offset_t laddr,
    vm_map_offset_t *lo, vm_map_offset_t *hi) {
    int kr = KERN_SUCCESS;
    vm_map_offset_t hdelta, ldelta;
    hdelta = ldelta = (vm_map_offset_t)0xFFFFFFFFFFFFF000ULL;
    if (ldelta > (laddr - entry->vme_start)) ldelta = laddr - entry->vme_start;
    if (hdelta > (entry->vme_end - laddr)) hdelta = entry->vme_end - laddr;
@CLIP@
    *lo = laddr - ldelta; *hi = laddr + hdelta;
    return kr;
cleanup:
    return kr;
}
int main(void) {
    /* the framebuffer: 0x1026000 bytes, its entry in a 16 KiB map 0x1028000 */
    struct device_pager fb = {{&device_pager_ops}, 0x1026000};
    struct vm_object object = {1, &fb.dev_pgr_hdr, 0};
    const struct vm_map_entry entry = {0x100000000ull, 0x100000000ull + 0x1028000, 0};
    for (vm_map_offset_t off = 0; off < 0x1026000; off += 0x1000) {
        vm_map_offset_t lo, hi;
        assert(block(&object, &entry, entry.vme_start + off, &lo, &hi) == KERN_SUCCESS);
        assert(lo == entry.vme_start && hi == entry.vme_start + 0x1026000);   /* the range, nothing after it */
    }
    vm_map_offset_t lo, hi;
    assert(block(&object, &entry, entry.vme_start + 0x1026000, &lo, &hi) == KERN_MEMORY_ERROR);
    /* a mapping of part of the range at an offset, in a 4 KiB map: the entry ends first */
    const struct vm_map_entry part = {0x200000000ull, 0x200000000ull + 0x3000, 0x5000};
    assert(block(&object, &part, part.vme_start + 0x1000, &lo, &hi) == KERN_SUCCESS);
    assert(lo == part.vme_start && hi == part.vme_end);
    /* a pager that is not a device pager, and a superpage object without one: the entry bounds the block */
    struct device_pager other = {{&vnode_pager_ops}, 0x1000};
    struct vm_object vnode = {1, &other.dev_pgr_hdr, 0}, superpage = {0, MEMORY_OBJECT_NULL, 0};
    assert(block(&vnode, &entry, entry.vme_start, &lo, &hi) == KERN_SUCCESS && hi == entry.vme_end);
    assert(block(&superpage, &entry, entry.vme_start, &lo, &hi) == KERN_SUCCESS && hi == entry.vme_end);
    return 0;
}
""".replace("@HELPER@", helper).replace("@CLIP@", clip))

    def test_madvise_and_mincore_keep_to_the_pages_their_callers_mean(self) -> None:
        """Maps of 64-bit processes have 16 KiB pages and the kernel pages 4 KiB. madvise() leaves the alignment to
        mach_vm_behavior_set(), so malloc()'s MADV_FREE_REUSABLE of a 4 KiB piece frees that piece and not the live data
        next to it in the same 16 KiB page. mincore() writes one byte for each page of the process into the vector sized
        with getpagesize(), and a page reports the flags of any of its 4 KiB pages."""
        name = "0078-opd2515-vm-madvise-mincore-user-pages.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), ["bsd/kern/kern_mman.c"])
        hunks = _patch_hunks(name)
        before = "".join(b for b, _ in hunks)
        after = "".join(a for _, a in hunks)

        def one(pattern: str, text: str = after) -> str:
            found = re.findall(pattern, text)
            self.assertEqual(len(found), 1, pattern)
            return found[0]

        # madvise(): the mask of the range before mach_vm_behavior_set() aligns it per behavior
        self.assertIn("VM_SANITIZE_CALLER_MADVISE,\n\t           user_map, VM_SANITIZE_FLAGS_SIZE_ZERO_FALLTHROUGH", before)
        mask = one(r"VM_SANITIZE_CALLER_MADVISE,\n\t +([^\n]+), user_map,\n")
        # mincore(): before, one byte for each kernel page
        self.assertIn("\t\teffective_page_shift = PAGE_SHIFT;\n", before)
        self.assertIn("\t\t\tvecindex = (addr - first_addr) >> effective_page_shift;\n"
                      "\t\t\tkernel_vec[vecindex] = (char)mincoreinfo;\n", before)
        shifts = one(r"\n(\tvec_page_shift = [^\n]+\n\teffective_page_shift = [^\n]+\n\teffective_page_size = [^\n]+\n)")
        kvsize = one(r"\n(\tsize_t kernel_vec_size = [^\n]+\n)")
        chunk = one(r"\n(\t\tcur_vec_bytes = [^\n]+\n\t\tbzero\(kernel_vec, cur_vec_bytes\);\n)")
        loop = one(r"\n(\t\tfor \(infoindex = 0; [^\n]+\n\t\t\tpqueryinfo = info\[infoindex\]\.disposition;\n)")
        store = one(r"\n(\t\t\tvecindex = [^\n]+\n\t\t\tkernel_vec\[vecindex\] [^\n]+\n)")
        check = one(r"\n(\t\tassert\(vecindex == [^\n]+\n)")
        copy = one(r"\n(\t\terror = copyout\(kernel_vec, vec, [^\n]+\n)")
        advance = one(r"\n(\t\tvec \+= [^\n]+\n)")
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096
#define PAGE_MASK 0xfffull
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define trunc(x, m) ((uint64_t)(x) & ~(uint64_t)(m))
#define round(x, m) (((uint64_t)(x) + (m)) & ~(uint64_t)(m))
static int map_shift;
static uint64_t max_query;
#define MAX_PAGE_RANGE_QUERY max_query
#define vm_map_page_shift(m) ((void)(m), map_shift)
#define vm_map_page_mask(m) ((void)(m), (1ull << map_shift) - 1)
#define copyout(k, u, n) (memcpy((void *)(u), (k), (n)), 0)
enum { INCORE = 1, REFERENCED = 2, MODIFIED = 4 };
struct info { int disposition; };
static int disposition[1024];                   /* flags of each 4 KiB page from address 0 */

/* madvise(MADV_FREE_REUSABLE): madvise_sanitize(), then mach_vm_behavior_set() at the kernel page */
static void reusable(uint64_t mask, uint64_t addr, uint64_t len, uint64_t *lo, uint64_t *hi) {
    *lo = trunc(trunc(addr, mask), PAGE_MASK);
    *hi = round(round(addr + len, mask), PAGE_MASK);
}
static uint64_t madvise_mask(void) { void *user_map = 0; return @MASK@; }

static void mincore_vec(uint64_t size, char *uvec) {
    void *map = 0;
    uint64_t addr = 0, end = size, cur_end, infoindex = 0;
    uint64_t req_vec_size_pages, cur_vec_size_pages, vecindex = 0, cur_vec_bytes = 0;
    int effective_page_shift, effective_page_size, vec_page_shift, pqueryinfo, mincoreinfo, error = 0;
    uintptr_t vec = (uintptr_t)uvec;
@SHIFTS@
    req_vec_size_pages = size >> effective_page_shift;
    cur_vec_size_pages = MIN(req_vec_size_pages, (MAX_PAGE_RANGE_QUERY >> effective_page_shift));
@KVSIZE@
    char *kernel_vec = calloc(kernel_vec_size, 1);
    while (addr < end) {
        uint64_t first_addr = addr;
        cur_end = addr + (cur_vec_size_pages * effective_page_size);
@CHUNK@
        const struct info *info = (const struct info *)&disposition[addr >> effective_page_shift];
@LOOP@
            mincoreinfo = pqueryinfo;
@STORE@
        }
@CHECK@
@COPY@
        assert(!error);
@ADVANCE@
        req_vec_size_pages = (end - addr) >> effective_page_shift;
        cur_vec_size_pages = MIN(req_vec_size_pages, (MAX_PAGE_RANGE_QUERY >> effective_page_shift));
    }
    free(kernel_vec);
}

int main(void) {
    uint64_t lo, hi;
    map_shift = 14;
    /* malloc() frees the second 4 KiB of a 16 KiB page: that piece only; before, the whole 16 KiB page */
    reusable(madvise_mask(), 0x105000, 0x1000, &lo, &hi);
    assert(lo == 0x105000 && hi == 0x106000);
    reusable(vm_map_page_mask(0), 0x105000, 0x1000, &lo, &hi);
    assert(lo == 0x104000 && hi == 0x108000);
    map_shift = 12;
    assert(madvise_mask() == 0xfff);

    /* 16 KiB pages: page j has only its 4 KiB page j % 4 resident, every fifth page none */
    for (int j = 0; j < 256; j++) {
        if (j % 5) disposition[j * 4 + j % 4] = INCORE | (j % 3 ? REFERENCED : MODIFIED);
    }
    map_shift = 14;
    for (max_query = 0x4000; max_query <= 0x400000; max_query <<= 2) {
        for (uint64_t size = 0x4000; size <= 0x400000; size += 0x4000 * 7) {
            char *vec = malloc(size >> 14);    /* getpagesize() bytes per byte, as a program sizes it */
            mincore_vec(size, vec);
            for (uint64_t j = 0; j < size >> 14; j++) {
                assert(vec[j] == (j % 5 ? INCORE | (j % 3 ? REFERENCED : MODIFIED) : 0));
            }
            free(vec);
        }
    }
    /* maps of the kernel's page size: one byte for each 4 KiB page, as before */
    map_shift = 12;
    max_query = 0x10000;
    char *vec = malloc(0x40000 >> 12);
    mincore_vec(0x40000, vec);
    for (int i = 0; i < 0x40; i++) assert(vec[i] == (char)disposition[i]);
    free(vec);
    return 0;
}
""".replace("@MASK@", mask).replace("@SHIFTS@", shifts).replace("@KVSIZE@", kvsize).replace("@CHUNK@", chunk)
           .replace("@LOOP@", loop).replace("@STORE@", store).replace("@CHECK@", check).replace("@COPY@", copy)
           .replace("@ADVANCE@", advance))

    def test_file_reads_zeros_past_end_in_last_16k(self) -> None:
        """Maps of 64-bit processes have 16 KiB pages and the kernel pages 4 KiB. The 4 KiB pages of a file's last
        16 KiB page that lie wholly past its end have no data in the file system; vnode_pagein() zero-fills them in the
        cache instead of failing the read (SIGBUS), and ubc_setsize() drops them when the file shrinks."""
        name = "0080-opd2515-vm-file-zeros-past-end-in-last-16k.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), ["bsd/kern/ubc_subr.c", "bsd/vm/vnode_pager.c"])
        hunks = _patch_hunks(name)
        before = "".join(b for b, _ in hunks)
        after = "".join(a for _, a in hunks)
        func = after[after.index("static bool\nvnode_pagein_after_end(\n"):]
        func = func[:func.index("\n}\n") + 3]
        # called for the page the fault needs, with no UPL yet, before either way of asking the file system
        call = "\t\tif (vnode_pagein_after_end(vp, f_offset + upl_offset, &result)) {\n\t\t\terror = result;\n\t\t\tgoto out;\n\t\t}\n"
        site = next(a for b, a in hunks if "VFC_VFSVNOP_PAGEINV2" in b)
        self.assertEqual(site.count(call), 1)
        # right after the MAX_UPL_SIZE_BYTES check of the branch without a UPL
        self.assertTrue(site.startswith("\t\t\terror  = PAGER_ERROR;\n\t\t\tgoto out;\n\t\t}\n" + call), site)
        self.assertLess(site.index(call), site.index("\t\tif (vp->v_mount->mnt_vtable->vfc_vfsflags & VFC_VFSVNOP_PAGEINV2) {\n"))
        self.assertIn("\tolastpgend = round_page_64(osize);\n", before)
        olast = re.search(r"\n\tolastpgend = ([^;]+);\n", after).group(1)
        self._run_c(r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PAGE_SIZE 4096
#define PAGE_MASK 4095
#define PAGE_MAX_MASK 16383ull
#define round_page_64(x) (((uint64_t)(x) + PAGE_MASK) & ~(uint64_t)PAGE_MASK)
#define vm_map_round_page(x, pgmask) (((uint64_t)(x) + (pgmask)) & ~(uint64_t)(pgmask))
typedef uint64_t vm_object_offset_t;
typedef int64_t off_t_;
enum { PAGER_SUCCESS = 0, PAGER_ABSENT = 1, UPL_UBC_PAGEIN = 1, UPL_RET_ONLY_ABSENT = 2, VM_KERN_MEMORY_FILE = 3,
       UPL_ABORT_FREE_ON_EMPTY = 1, UPL_COMMIT_CLEAR_DIRTY = 1, UPL_COMMIT_FREE_ON_EMPTY = 2 };
/* one page of a file's cache and the file's size */
struct vnode { uint64_t size, grows_to; bool no_upl, present, valid, held; int zeroed, committed, aborted; };
typedef struct vnode *upl_t;
typedef struct vnode upl_page_info_t;
static uint64_t ubc_getsize(struct vnode *vp) { return vp->size; }
static int ubc_create_upl_kernel(struct vnode *vp, uint64_t off, int size, upl_t *upl, upl_page_info_t **pl, int flags, int tag) {
    assert(!(off & PAGE_MASK) && size == PAGE_SIZE && flags == (UPL_UBC_PAGEIN | UPL_RET_ONLY_ABSENT) && tag == VM_KERN_MEMORY_FILE);
    *upl = NULL;
    if (vp->no_upl) return 5;
    vp->held = true;
    if (vp->grows_to) vp->size = vp->grows_to;          /* a write extends the file before the UPL is held */
    *upl = *pl = vp;
    return 0;
}
static void ubc_upl_range_needed(upl_t upl, int page, int count) { assert(upl->held && page == 0 && count == 1); }
static bool upl_page_present(upl_page_info_t *pl, int page) { return pl[page].present; }
static bool upl_valid_page(upl_page_info_t *pl, int page) { return pl[page].valid; }
static void cluster_zero(upl_t upl, int off, int size, void *bp) { assert(upl->held && !off && size == PAGE_SIZE && !bp); upl->zeroed++; }
static void ubc_upl_commit_range(upl_t upl, int off, int size, int flags) {
    assert(upl->held && !off && size == PAGE_SIZE && flags == (UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY));
    upl->held = false; upl->committed++;
}
static void ubc_upl_abort_range(upl_t upl, int off, int size, int flags) {
    assert(upl->held && !off && size == PAGE_SIZE && flags == UPL_ABORT_FREE_ON_EMPTY);
    upl->held = false; upl->aborted++;
}
@FUNC@
static uint64_t olastpgend(off_t_ osize) { return (uint64_t)(@OLAST@); }

int main(void) {
    for (uint64_t size = 0; size <= 0x24000; size += 0x400) {
        for (uint64_t off = 0; off < 0x28000; off += PAGE_SIZE) {
            const bool past = off >= round_page_64(size) && off < vm_map_round_page(size, PAGE_MAX_MASK);
            int result = -1;
            struct vnode page = {.size = size, .present = true};
            assert(vnode_pagein_after_end(&page, off, &result) == past);
            if (!past) {                                 /* left to the file system */
                assert(result == -1 && !page.held && !page.zeroed && !page.aborted);
                continue;
            }
            assert(result == PAGER_SUCCESS && page.zeroed == 1 && page.committed == 1 && !page.aborted && !page.held);
            struct vnode cached = {.size = size, .present = true, .valid = true};      /* filled by another fault */
            assert(vnode_pagein_after_end(&cached, off, &result) && result == PAGER_SUCCESS && !cached.zeroed && cached.aborted == 1);
            struct vnode resident = {.size = size};                                    /* UPL_RET_ONLY_ABSENT skipped it */
            assert(vnode_pagein_after_end(&resident, off, &result) && result == PAGER_SUCCESS && !resident.zeroed && resident.aborted == 1);
            struct vnode grown = {.size = size, .grows_to = off + 1, .present = true};
            assert(vnode_pagein_after_end(&grown, off, &result) && result == PAGER_SUCCESS && !grown.zeroed && grown.aborted == 1);
            struct vnode gone = {.size = size, .no_upl = true};
            assert(vnode_pagein_after_end(&gone, off, &result) && result == PAGER_ABSENT && !gone.zeroed);
        }
    }
    /* the tablet's 5000-byte file: 0x2000 and 0x3000 read zeros, 0x4000 still fails */
    int result;
    struct vnode p2 = {.size = 5000, .present = true}, p4 = {.size = 5000, .present = true};
    assert(vnode_pagein_after_end(&p2, 0x2000, &result) && p2.zeroed);
    assert(!vnode_pagein_after_end(&p4, 0x4000, &result));
    /* a file that shrinks invalidates up to the 16 KiB page of its old end, where zero pages may be */
    for (off_t_ osize = 0; osize <= 0x24000; osize += 0x3ff) {
        assert(olastpgend(osize) == vm_map_round_page(osize, PAGE_MAX_MASK));
        assert(olastpgend(osize) >= round_page_64(osize));
    }
    return 0;
}
""".replace("@FUNC@", func).replace("@OLAST@", olast))

    def test_file_pageout_leaves_stores_past_end_in_last_16k(self) -> None:
        """A shared writable map can store into the zero pages past a file's end in its last 16 KiB page. The file
        system fails to page out an offset at or past the end, so vnode_pageout() takes those dirty pages out of a
        request without a UPL before the file system sees it and lets them go dirty, never dropped (a write() that
        extends the file fills its pages before the size is set), and leaves them to it if the file has grown over
        them."""
        name = "0080-opd2515-vm-file-zeros-past-end-in-last-16k.patch"
        hunks = _patch_hunks(name)
        after = "".join(a for _, a in hunks)
        func = after[after.index("static upl_size_t\nvnode_pageout_after_end(\n"):]
        func = func[:func.index("\n}\n") + 3]
        # first thing for a request without a UPL, before either way of calling the file system
        call = ("\t\tsize = vnode_pageout_after_end(vp, f_offset, size, flags);\n\t\tif (size == 0) {\n\t\t\tgoto out;\n"
                "\t\t}\n\t\tisize = (int)size;\n")
        site = next(a for b, a in hunks if "VFC_VFSVNOP_PAGEOUTV2" in b)
        self.assertTrue(site.startswith("\tif (upl == NULL) {\n\t\tint                     request_flags;\n\n" + call), site)
        self.assertLess(site.index(call), site.index("VFC_VFSVNOP_PAGEOUTV2"))
        self.assertNotIn("DUMP", func)
        self.assertNotIn("CLEAR_DIRTY", func)
        self._run_c(r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PAGE_SIZE 4096
#define PAGE_MASK 4095
#define PAGE_MAX_MASK 16383ull
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define round_page_64(x) (((uint64_t)(x) + PAGE_MASK) & ~(uint64_t)PAGE_MASK)
#define vm_map_round_page(x, pgmask) (((uint64_t)(x) + (pgmask)) & ~(uint64_t)(pgmask))
typedef uint64_t vm_object_offset_t;
typedef uint32_t upl_size_t;
enum { KERN_SUCCESS = 0, UPL_MSYNC = 0x10, UPL_IOSYNC = 0x20, UPL_UBC_MSYNC = 0x100, UPL_UBC_PAGEOUT = 0x200,
       UPL_RET_ONLY_DIRTY = 0x400, VM_KERN_MEMORY_FILE = 3, UPL_ABORT_FREE_ON_EMPTY = 1, UPL_ABORT_DUMP_PAGES = 2 };
/* a file's size and the one UPL taken on its cache */
struct vnode { uint64_t size, grows_to, grows_late; bool fail, null_upl, held; uint64_t start; upl_size_t len; int flags, aborts, abort_flags; };
typedef struct vnode *upl_t;
typedef struct vnode upl_page_info_t;
static uint64_t ubc_getsize(struct vnode *vp) { return vp->size; }
static int ubc_create_upl_kernel(struct vnode *vp, uint64_t off, upl_size_t size, upl_t *upl, upl_page_info_t **pl,
    int flags, int tag) {
    assert(!vp->held && !(off & PAGE_MASK) && size && !(size & PAGE_MASK) && tag == VM_KERN_MEMORY_FILE);
    vp->start = off; vp->len = size; vp->flags = flags;
    *upl = NULL;
    if (vp->fail) return 5;
    if (vp->grows_to) vp->size = vp->grows_to;          /* a write extends the file before the UPL is held */
    if (vp->null_upl) return KERN_SUCCESS;
    vp->held = true;
    *upl = *pl = vp;
    return KERN_SUCCESS;
}
static void ubc_upl_abort_range(upl_t upl, upl_size_t off, upl_size_t size, int flags) {
    assert(upl->held && !off && size == upl->len);
    upl->held = false; upl->aborts++; upl->abort_flags = flags;
    if (upl->grows_late) upl->size = upl->grows_late;   /* a write extends the file as the UPL is let go */
}
@FUNC@

int main(void) {
    for (uint64_t fsize = 0; fsize <= 0x24000; fsize += 0x400) {
        const uint64_t past = round_page_64(fsize), end16 = vm_map_round_page(fsize, PAGE_MAX_MASK);
        for (uint64_t off = 0; off < 0x28000; off += PAGE_SIZE) {
            for (upl_size_t size = PAGE_SIZE; size <= 0x8000; size += PAGE_SIZE) {
                for (int msync = 0; msync < 2; msync++) {
                    const int flags = msync ? UPL_MSYNC : UPL_IOSYNC;
                    const uint64_t start = MAX(off, past);
                    const bool drop = start < off + size && off + size <= end16;
                    struct vnode f = {.size = fsize};
                    upl_size_t left = vnode_pageout_after_end(&f, off, size, flags);
                    if (!drop) {                         /* all left to the file system, the cache untouched */
                        assert(left == size && !f.len && !f.aborts);
                        continue;
                    }
                    /* the dirty pages past the end's page are held and let go dirty; the file system gets the rest */
                    assert(left == start - off && f.start == start && f.len == off + size - start && !f.held);
                    assert(f.flags == ((msync ? UPL_UBC_MSYNC : UPL_UBC_PAGEOUT) | UPL_RET_ONLY_DIRTY));
                    assert(f.aborts == 1 && f.abort_flags == UPL_ABORT_FREE_ON_EMPTY);
                    struct vnode grown = {.size = fsize, .grows_to = start + 1};   /* grown by the time it is let go */
                    assert(vnode_pageout_after_end(&grown, off, size, flags) == size);
                    assert(grown.aborts == 1 && grown.abort_flags == UPL_ABORT_FREE_ON_EMPTY && !grown.held);
                    struct vnode late = {.size = fsize, .grows_late = start + 1};
                    assert(vnode_pageout_after_end(&late, off, size, flags) == size && late.aborts == 1);
                    struct vnode failed = {.size = fsize, .fail = true}, none = {.size = fsize, .null_upl = true};
                    assert(vnode_pageout_after_end(&failed, off, size, flags) == size && !failed.aborts);
                    assert(vnode_pageout_after_end(&none, off, size, flags) == size && !none.aborts);
                }
            }
        }
    }
    /* the tablet's 5000-byte file: the pageout of 0x2000 or 0x3000 ends without I/O, an msync of 0x1000-0x4000 writes
     * the page with the end only, 0x4000 on is the file system's as before */
    struct vnode a = {.size = 5000}, b = {.size = 5000}, c = {.size = 5000}, d = {.size = 5000};
    assert(vnode_pageout_after_end(&a, 0x2000, PAGE_SIZE, UPL_IOSYNC) == 0 && a.aborts == 1);
    assert(vnode_pageout_after_end(&b, 0x3000, PAGE_SIZE, 0) == 0 && b.aborts == 1);
    assert(vnode_pageout_after_end(&c, 0x1000, 0x3000, UPL_MSYNC) == 0x1000 && c.start == 0x2000 && c.len == 0x2000);
    assert(vnode_pageout_after_end(&d, 0x4000, PAGE_SIZE, 0) == PAGE_SIZE && !d.aborts);
    return 0;
}
""".replace("@FUNC@", func))

    def test_copies_keep_to_the_pages_of_each_map(self) -> None:
        """Memory copied in from a 64-bit process is held as whole 16 KiB pages. Out-of-line memory of a message is
        mapped as it is only when it is aligned to the receiver's pages; a copy put into kernel_map keeps only the 4 KiB
        pages its data is on, the ones the kernel frees; a physical copy for a 16 KiB map spans whole 16 KiB."""
        name = "0081-opd2515-vm-copies-keep-to-target-pages.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), ["osfmk/ipc/ipc_kmsg.c", "osfmk/vm/vm_map.c"])
        hunks = _patch_hunks(name)
        before = "".join(b for b, _ in hunks)
        after = "".join(a for _, a in hunks)
        self.assertIn("\t\t    (trunc_page(copy->offset) != copy->offset ||\n\t\t    round_page(dsc->size) != dsc->size)) {\n", before)
        misaligned = re.search(r"\(copy->type == VM_MAP_COPY_ENTRY_LIST\) &&\n\t\t    \((.+?)\)\) \{\n\t\t\tmisaligned = TRUE;", after, re.S).group(1)
        func = after[after.index("static void\nvm_map_copy_trim_to_target(\n"):]
        func = func[:func.index("\n}\n") + 3]
        # in vm_map_copyout_internal(), after vm_map_copy_adjust_to_target() for a copy of another page size
        hook = next(a for b, a in hunks if "\t\t\tcopy = target_copy;\n\t\t}\n\t\tcopy_size = copy->size;\n\t}\n" in b)
        self.assertRegex(hook, r"^\t\t\tcopy = target_copy;\n\t\t\}\n\t\tcopy_size = copy->size;\n"
                               r"\t\tif \(VM_MAP_COPY_PAGE_SHIFT\(copy\) > VM_MAP_PAGE_SHIFT\(dst_map\)\) \{\n"
                               r"(\t\t\t/\*[^\n]*\*/\n)?\t\t\tvm_map_copy_trim_to_target\(copy, dst_map\);\n\t\t\}\n\t\}\n")
        self.assertIn("\tsize = VM_MAP_ROUND_PAGE(copy_map->size, PAGE_MASK);\n", before)
        physcopy = re.search(r"\n\tsize = (VM_MAP_ROUND_PAGE\(copy_map->size,\s+MAX\(PAGE_MASK, VM_MAP_PAGE_MASK\(target_map\)\)\));\n",
                             after).group(1)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define PAGE_MASK 0xfffull
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define trunc_page(x) ((uint64_t)(x) & ~PAGE_MASK)
#define round_page(x) (((uint64_t)(x) + PAGE_MASK) & ~PAGE_MASK)
#define vm_map_trunc_page(x, mask) ((uint64_t)(x) & ~(uint64_t)(mask))
#define vm_map_round_page(x, mask) (((uint64_t)(x) + (mask)) & ~(uint64_t)(mask))
#define VM_MAP_ROUND_PAGE(x, mask) vm_map_round_page(x, mask)
typedef uint64_t vm_map_offset_t, vm_map_size_t;
typedef struct { int shift; } *vm_map_t;
#define VM_MAP_PAGE_SHIFT(map) ((map)->shift)
#define VM_MAP_PAGE_MASK(map) ((1ull << (map)->shift) - 1)

/* a copy: entries of whole pages in a row from the first one's start, as vm_map_copyin() makes them */
struct entry { uint64_t start, end; };
typedef struct {
    struct { uint16_t page_shift; } cpy_hdr;
    uint64_t offset, size;
    int n;
    struct entry e[8];
} *vm_map_copy_t;
#define VM_MAP_COPY_PAGE_SHIFT(copy) ((copy)->cpy_hdr.page_shift)
#define VM_MAP_COPY_PAGE_MASK(copy) ((1ull << (copy)->cpy_hdr.page_shift) - 1)

/* vm_map_copy_trim(): [trim_start, trim_end) from the first entry's start, clipped at the new page size, goes */
static void vm_map_copy_trim(vm_map_copy_t copy, uint16_t new_shift, uint64_t trim_start, uint64_t trim_end) {
    const uint64_t mask = (1ull << new_shift) - 1;
    assert(copy->n > 0);
    trim_start += copy->e[0].start;
    trim_end += copy->e[0].start;
    assert(!(trim_start & mask) && !(trim_end & mask));
    struct entry kept[16];
    int k = 0;
    for (int i = 0; i < copy->n; i++) {
        struct entry e = copy->e[i];
        if (e.end <= trim_start || e.start >= trim_end) { kept[k++] = e; continue; }
        if (e.start < trim_start) kept[k++] = (struct entry){e.start, trim_start};
        if (e.end > trim_end) kept[k++] = (struct entry){trim_end, e.end};
        copy->size -= (e.end < trim_end ? e.end : trim_end) - (e.start > trim_start ? e.start : trim_start);
    }
    assert(k <= 8);
    memcpy(copy->e, kept, sizeof(kept[0]) * (size_t)k);
    copy->n = k;
}
@FUNC@
struct dsc { uint32_t size; };
static int misaligned(vm_map_copy_t copy, const struct dsc *dsc, vm_map_t map) { return @MISALIGNED@; }
static uint64_t physcopy_size(vm_map_copy_t copy_map, vm_map_t target_map) { return @PHYSCOPY@; }

int main(void) {
    __typeof__(*(vm_map_t)0) kernel = {12}, process = {14};
    for (uint64_t offset = 0x100000; offset < 0x108000; offset += 0x400) {
        for (uint64_t size = 1; size < 0xc000; size += 0x3ff) {
            /* copied in from a 16 KiB map, in one to three entries of whole 16 KiB pages */
            const uint64_t start = vm_map_trunc_page(offset, 0x3fff), end = vm_map_round_page(offset + size, 0x3fff);
            for (int split = 0; split < 3; split++) {
                __typeof__(*(vm_map_copy_t)0) copy = {{14}, offset, size, 0, {{0}}};
                uint64_t at = start;
                while (at < end) {
                    uint64_t next = (split && at + 0x4000 * split < end) ? at + 0x4000 * split : end;
                    copy.e[copy.n++] = (struct entry){at, next};
                    at = next;
                }
                vm_map_copy_trim_to_target(&copy, &kernel);
                assert(copy.offset == offset && copy.size == size && copy.cpy_hdr.page_shift == 12);
                assert(copy.n > 0 && copy.e[0].start == trunc_page(offset) && copy.e[copy.n - 1].end == round_page(offset + size));
                for (int i = 1; i < copy.n; i++) assert(copy.e[i].start == copy.e[i - 1].end);
                /* what vm_map_copyout() maps is what the kernel frees: [trunc_page(addr), round_page(addr + size)) */
                assert(round_page(offset + size) - trunc_page(offset) ==
                       vm_map_round_page(copy.offset + copy.size, VM_MAP_COPY_PAGE_MASK(&copy)) - vm_map_trunc_page(copy.offset, VM_MAP_COPY_PAGE_MASK(&copy)));
            }
        }
    }
    __typeof__(*(vm_map_copy_t)0) empty = {{14}, 0x101000, 0, 1, {{0x100000, 0x104000}}};
    vm_map_copy_trim_to_target(&empty, &kernel);
    assert(empty.n == 1 && empty.cpy_hdr.page_shift == 14);

    /* out-of-line memory: the tablet's buffers at 0x1000 and 0x2000 into a 16 KiB page are copied, not mapped */
    const struct dsc big = {0x40000}, odd = {0x40100};
    __typeof__(*(vm_map_copy_t)0) at1 = {{14}, 0x101000, 0x40000, 0, {{0}}}, at2 = {{14}, 0x102000, 0x40000, 0, {{0}}};
    __typeof__(*(vm_map_copy_t)0) at4 = {{14}, 0x104000, 0x40000, 0, {{0}}};
    assert(misaligned(&at1, &big, &process) && misaligned(&at2, &big, &process));
    assert(!misaligned(&at4, &big, &process) && misaligned(&at4, &odd, &process));
    assert(!misaligned(&at1, &big, &kernel) && misaligned(&at4, &odd, &kernel));
    /* a physical copy for a 16 KiB map spans whole 16 KiB; for a 4 KiB map whole 4 KiB */
    __typeof__(*(vm_map_copy_t)0) phys = {{12}, 0, 0x5000, 0, {{0}}};
    assert(physcopy_size(&phys, &process) == 0x8000 && physcopy_size(&phys, &kernel) == 0x5000);
    return 0;
}
""".replace("@FUNC@", func).replace("@MISALIGNED@", misaligned).replace("@PHYSCOPY@", physcopy))

    def test_shm_committed_in_the_pages_it_is_taken_off_in(self) -> None:
        """shm_deallocate_segment() takes a segment off shm_committed in pages of its size rounded to the current map's
        page (16 KiB for a 64-bit process); shmget() counts it rounded the same way, so the count does not go negative
        and fail later segments with ENOMEM."""
        name = "0082-opd2515-shm-committed-in-process-pages.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), ["bsd/kern/sysv_shm.c"])
        ((before, after),) = _patch_hunks(name)
        self.assertIn("\tif (mach_vm_round_page_overflow(uap->size, &total_size)) {\n\t\treturn EINVAL;\n\t}\n"
                      "\tif ((user_ssize_t)(shm_committed + btoc(total_size)) > shminfo.shmall) {\n", before)
        rounding = re.search(r"\n\ttotal_size = ([^;]+);\n\tif \(\(user_ssize_t\)\(shm_committed \+ btoc\(total_size\)\) > shminfo\.shmall\) \{\n",
                             after).group(1)
        self.assertEqual(rounding, "vm_map_round_page(total_size, vm_map_page_mask(current_map()))")
        # shm_deallocate_segment() of xnu-12377.121.6, which the series leaves as it is
        self.assertNotIn("shm_deallocate_segment(struct shmid_kernel", patch)
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#define PGSHIFT 12
#define NBPG 4096
#define btoc(x) (((unsigned)(x) + (NBPG - 1)) >> PGSHIFT)
#define vm_map_round_page(x, pgmask) (((uint64_t)(x) + (pgmask)) & ~(uint64_t)(pgmask))
static int map_shift;
#define vm_map_page_mask(m) ((void)(m), (1ull << map_shift) - 1)
#define current_map() 0
static unsigned counted(uint64_t segsz) {                      /* shmget(): one memory entry of total_size */
    uint64_t total_size = vm_map_round_page(segsz, 0xfff);      /* mach_vm_round_page_overflow() */
    total_size = @ROUNDING@;
    return btoc(total_size);
}
static unsigned taken_off(uint64_t segsz) { return btoc(vm_map_round_page(segsz, vm_map_page_mask(current_map()))); }
int main(void) {
    for (map_shift = 12; map_shift <= 14; map_shift += 2) {
        int shm_committed = 0;
        for (uint64_t segsz = 1; segsz <= 0x100000; segsz += 0x3ff) {
            shm_committed += counted(segsz);
            shm_committed -= taken_off(segsz);
            assert(shm_committed == 0);
        }
    }
    map_shift = 14;
    assert(counted(5000) == 4 && btoc(vm_map_round_page(5000, 0xfff)) == 2);    /* xnu's own count: 2 in, 4 out */
    return 0;
}
""".replace("@ROUNDING@", rounding))

    def test_user_space_sees_one_page_size(self) -> None:
        """User processes have 16 KiB pages and the kernel pages 4 KiB. The commpage, host_page_size() and vm.pagesize
        give 16 KiB, counts of pages that leave the kernel are in 16 KiB pages, and region, page and memory entry
        queries count a 16 KiB page once for any of its 4 KiB pages; the ulock key stays the 4 KiB page of the address
        and IOKit keeps the counts of memory entries in 4 KiB pages."""
        name = "0083-opd2515-vm-user-space-one-page-size.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(sorted(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M)), sorted([
            "bsd/kern/kern_memorystatus.c", "bsd/kern/kern_newsysctl.c", "bsd/kern/kern_sysctl.c", "bsd/kern/sys_ulock.c",
            "bsd/sys/sysctl.h", "bsd/vm/vm_unix.c", "iokit/Kernel/IOMemoryDescriptor.cpp",
            "osfmk/arm/commpage/commpage.c", "osfmk/kern/host.c", "osfmk/mach/vm_param.h", "osfmk/vm/bsd_vm.c",
            "osfmk/vm/vm_iokit.h", "osfmk/vm/vm_map.c", "osfmk/vm/vm_map_internal.h", "osfmk/vm/vm_memory_entry.c",
            "osfmk/vm/vm_object.c", "osfmk/vm/vm_object_internal.h"]))
        hunks = _patch_hunks(name)
        before = "".join(b for b, _ in hunks)
        after = "".join(a for _, a in hunks)

        def one(pattern: str, text: str = after, flags: int = 0) -> str:
            found = re.findall(pattern, text, flags)
            self.assertEqual(len(found), 1, pattern)
            return found[0]

        # page sizes: the commpage (vm_kernel_page_size, host_page_size()), the MIG routine, vm.pagesize
        for slot in ("_COMM_PAGE_KERNEL_PAGE_SHIFT_LEGACY + _COMM_PAGE_RW_OFFSET",
                     "_COMM_PAGE_KERNEL_PAGE_SHIFT + _COMM_PAGE_RO_OFFSET"):
            self.assertIn(f"*((uint8_t*)({slot})) = (uint8_t) page_shift;", before)
            self.assertIn(f"*((uint8_t*)({slot})) = (uint8_t) PAGE_MAX_SHIFT;", after)
        changed = re.findall(r"^[-+]\t[^\n]*", patch, re.M)
        self.assertFalse([line for line in changed if "USER_PAGE_SHIFT" in line])   # the user page sizes stay
        self.assertIn("\t*out_page_size = PAGE_SIZE;\n", before)
        self.assertIn("\t*out_page_size = PAGE_MAX_SIZE;\n", after)
        self.assertIn("SYSCTL_INT(_vm, OID_AUTO, pagesize, CTLFLAG_RD | CTLFLAG_LOCKED,\n    (int *)NULL, PAGE_MAX_SIZE, ", after)

        # sysctls of page counts: every one in 16 KiB pages, none left as before
        user_pages = {
            "_vm": ["vm_page_free_target", "page_reusable_count", "page_free_count", "page_speculative_count",
                    "page_cleaned_count", "page_throttled_count", "page_pageable_internal_count",
                    "page_pageable_external_count", "page_realtime_count", "page_shared_region_count",
                    "page_secluded_target", "page_secluded_count", "page_secluded_count_free",
                    "page_secluded_count_inuse", "page_secluded_count_over_target", "pages", "pages_excluded",
                    "page_wire_count", "lopage_free_count", "page_stolen_count", "page_swapped_count",
                    "compressor_segment_pages_compressed_limit", "compressor_segment_pages_compressed"],
            "_vm_compressor": ["pages_compressed", "pages_compressed_incore", "pages_compressed_incore_late_swapout",
                               "pages_compressed_limit", "pages_swapped", "pages_swapped_pressure",
                               "pages_swapped_freezer", "pages_swapped_scavenger", "pages_swapped_donated",
                               "pages_swapped_darkwake", "pages_swap", "pages_swap_pressure", "pages_swap_freezer",
                               "pages_swap_scavenger", "pages_swap_donated", "pages_swap_darkwake"],
        }
        counters = ["page_purgeable_count", "page_purgeable_wired_count", "vm_page_internal_count",
                    "vm_page_external_count"]
        for parent, names in user_pages.items():
            for oid in names:
                self.assertRegex(before, rf"SYSCTL_(U?INT|QUAD)\({parent}, OID_AUTO, {oid},\s", oid)
                self.assertRegex(after, rf"\nSYSCTL_USER_PAGES\({parent}, {oid},\s", oid)
                self.assertNotRegex(after, rf"SYSCTL_(U?INT|QUAD)\({parent}, OID_AUTO, {oid},\s", oid)
        for oid in counters:
            self.assertRegex(before, rf"SYSCTL_SCALABLE_COUNTER\(_vm, {oid},", oid)
            self.assertRegex(after, rf"SYSCTL_SCALABLE_COUNTER_USER_PAGES\(_vm, {oid},", oid)
        self.assertIn("page_free_wanted = VM_USER_PAGES(mach_vm_ctl_page_free_wanted());", after)
        self.assertIn("pages_wanted = VM_USER_PAGES_ROUND(pages_wanted);", after)
        self.assertIn("pages_reclaimed = VM_USER_PAGES(pages_reclaimed);", after)

        # host statistics: counts of pages converted, events not; the wired count after its MTE adjustment
        stats = "".join(a for b, a in hunks if "\tstat->" in b)
        for field in ("free_count", "active_count", "inactive_count", "zero_fill_count", "reactivations", "pageins",
                      "pageouts", "purges", "speculative_count", "throttled_count", "compressor_page_count",
                      "compressions", "decompressions", "swapins", "swapouts", "external_page_count",
                      "internal_page_count", "total_uncompressed_pages_in_compressor", "swapped_count"):
            self.assertRegex(stats, rf"\tstat->{field} = VM_USER_PAGES\(", field)
        self.assertRegex(stats, r"\tstat->purgeable_count =\n\t +VM_STATISTICS_TRUNCATE_TO_32_BIT\(VM_USER_PAGES\(")
        for field in ("faults", "cow_faults", "lookups", "hits"):
            self.assertIn(f"\tstat->{field} = host_vm_stat.{field};\n", stats)
        self.assertIn("stat->wire_count -= mteinfo_tag_storage_active_zero_locked();\n#endif /* HAS_MTE */\n"
                      "\tstat->wire_count = VM_USER_PAGES(stat->wire_count);\n", stats)
        stat32 = "".join(a for b, a in hunks if "stat32->" in b)
        for field in ("free_count", "inactive_count", "wire_count", "zero_fill_count", "reactivations", "pageins",
                      "pageouts"):
            self.assertRegex(stat32, rf"\tstat32->{field} = VM_STATISTICS_TRUNCATE_TO_32_BIT\(VM_USER_PAGES\(", field)
        self.assertIn("\t\tstat32->active_count = VM_USER_PAGES(stat32->active_count);\n", stat32)
        # jetsam snapshot entries
        self.assertEqual(after.count("/ PAGE_MAX_SIZE);"), 10)
        self.assertEqual(after.count("= VM_USER_PAGES((uint64_t)"), 6)

        # region and page queries: the caller's page size also on a 4 KiB kernel (vm_map_page_info() as it is, for
        # mach_vm_page_info() and mach_vm_page_query()); the ulock key is the 4 KiB page of the address
        self.assertIn("\tif (PAGE_SIZE == (4096)) {\n\t\t/* x86_64 and 4k watches: always use 4k */\n", before)
        self.assertNotIn("x86_64 and 4k watches", after)
        self.assertFalse([line for line in changed if "unspecified" in line or line.startswith("+")
                          and "vm_map_page_info(" in line])
        ulock = "".join(a for b, a in hunks if "vm_map_page_info(current_map(), uaddr," in b)
        self.assertIn("\tret = vm_map_page_range_info_internal(current_map(), uaddr, uaddr + 1, PAGE_SHIFT,\n"
                      "\t    VM_PAGE_INFO_BASIC, (vm_page_info_t)&info, &count);\n", ulock)
        self.assertNotIn("vm_map_page_info(", ulock)

        # memory entries: the MIG routine in 16 KiB pages, IOKit in 4 KiB pages
        self.assertIn("\t\terr = mach_memory_entry_get_kernel_page_counts(entries->entry, &resident, &dirty, &swapped);\n",
                      after)
        self.assertIn("\treturn memory_entry_get_page_counts(entry_port, true,\n", one(
            r"\n(kern_return_t\nmach_memory_entry_get_page_counts\(\n.*?\n\}\n)", flags=re.S))
        self.assertIn("\treturn memory_entry_get_page_counts(entry_port, false,\n", one(
            r"\n(kern_return_t\nmach_memory_entry_get_kernel_page_counts\(\n.*?\n\}\n)", flags=re.S))
        self.assertIn("\tif (user_pages) {\n\t\tkr = vm_object_get_user_page_counts(object, offset, size,\n", after)
        user_counts = one(r"\n(kern_return_t\nvm_object_get_user_page_counts\(\n.*?\n\}\n)", flags=re.S)
        self.assertEqual(after.count("vm_map_region_top_walk(ctx->vmlc_map, entry, "), 2)

        params = "\n".join(one(rf"\n(#define {m}\b(?:[^\n]*\\\n)*[^\n]*)") for m in
                           ("VM_USER_PAGES_SHIFT", "VM_USER_PAGES", "VM_USER_PAGES_ROUND"))
        sysctl_macros = "\n".join(one(rf"\n(#define {m}\(parent(?:[^\n]*\\\n)*[^\n]*)") for m in
                                  ("SYSCTL_USER_PAGES", "SYSCTL_SCALABLE_COUNTER_USER_PAGES"))
        handlers = "\n".join(one(rf"\n(int\n{h} SYSCTL_HANDLER_ARGS\n\{{\n.*?\n\}}\n)", flags=re.S) for h in
                             ("scalable_counter_user_pages_sysctl_handler", "user_pages_sysctl_handler"))
        top = one(r"\n(\t\tint shift = vm_self_region_page_shift\(map\) - PAGE_SHIFT;\n\t\tif \(shift > 0\) \{\n.*?\n\t\t\}\n)",
                  flags=re.S)
        fold = one(r"\n(static void\nvm_map_region_walk_fold\(\n.*?\n\}\n)", flags=re.S)
        step_size = one(r"\n(\tstep_size = [^\n]+\n)")
        trunc = one(r"\n(\toffset = vm_map_trunc_page\(offset, step_size - 1\);\n)")
        walk_loop = one(r"\n(\t\tfor \(last_offset = offset \+ range;\n\t\t    offset < last_offset;\n\t\t    offset \+= step_size, va \+= step_size\) \{\n)")
        walk_fold = one(r"\n(\t\t\tif \(step_size != effective_page_size &&\n.*?\n\t\t\t\}\n)", flags=re.S)
        self.assertIn("\tvm_page_disposition_t   disp,\n\tboolean_t               more_of_page)\n", after)
        more = one(r"\n\t\tbasic_info = \(vm_page_info_basic_t\)info_addr;\n(\t\tif \(more_of_page\) \{\n.*?\n\t\t\}\n)"
                   r"\t\tbasic_info->disposition = disp;\n", flags=re.S)
        step = one(r"\n(\tstep = effective_page_size;\n\tif \(effective_page_shift <= VM_MAP_PAGE_SHIFT\(original_map\)\) \{\n.*?\n\t\}\n)",
                   flags=re.S)
        populate_call = one(r"\n\t\t\tvm_map_page_info_populate\(flavor, \(uintptr_t\)info,\n\t\t\t    \(vm_object_id_t\)VM_KERNEL_ADDRHASH\(curr_object\),\n"
                            r"\t\t\t    curr_object_offs \+ offset_in_page,\n\t\t\t    object_ref, depth, disposition,\n\t\t\t    ([^\n]+)\);\n")
        self._run_c(r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define PAGE_SIZE_64 4096ull
#define PAGE_MAX_MASK 16383ull
typedef uint64_t vm_object_offset_t, vm_object_size_t;
typedef int kern_return_t;
enum { KERN_SUCCESS = 0, KERN_INVALID_ARGUMENT = 4 };
enum { RES = 1, DIRTY = 2, MODIFIED = 4, WPMAPPED = 8, SWAPPED = 16 };
static int kpage[512];                         /* the state of each 4 KiB page of the object */
struct vm_page { int k; bool vmp_dirty, vmp_wpmapped; } pages[512];
typedef struct vm_page *vm_page_t;
typedef struct { int locked; } *vm_object_t;
#define VM_OBJECT_NULL ((vm_object_t)0)
#define VM_PAGE_NULL ((vm_page_t)0)
#define vm_object_lock_assert_exclusive(o) assert((o)->locked)
#define VM_PAGE_GET_PHYS_PAGE(p) (p)
static vm_page_t vm_page_lookup(vm_object_t o, vm_object_offset_t off) {
    (void)o;
    struct vm_page *p = &pages[off >> 12];
    p->k = kpage[off >> 12];
    p->vmp_dirty = p->k & DIRTY;
    p->vmp_wpmapped = p->k & WPMAPPED;
    return (p->k & RES) ? p : VM_PAGE_NULL;
}
static bool pmap_is_modified(vm_page_t p) { return p->k & MODIFIED; }
static bool page_is_paged_out(vm_object_t o, vm_object_offset_t off) { (void)o; return kpage[off >> 12] & SWAPPED; }
@USER_COUNTS@
int main(void) {
    unsigned seed = 7;
    for (int k = 0; k < 512; k++) {
        seed = seed * 1103515245 + 12345;
        int r = (seed >> 16) & 31;
        kpage[k] = (r & 1) ? RES | (r & (DIRTY | MODIFIED | WPMAPPED)) : (r & SWAPPED);
    }
    struct { int locked; } obj = {1};
    vm_object_t o = (vm_object_t)&obj;
    for (vm_object_offset_t off = 0; off < 0x80000; off += 0x4000) {
        for (vm_object_size_t size = 0x1000; off + size <= 0x200000; size += 0x5000) {
            uint64_t r = 9, d = 9, sw = 9, wr = 0, wd = 0, ws = 0;
            assert(vm_object_get_user_page_counts(o, off, size, &r, &d, &sw) == KERN_SUCCESS);
            for (vm_object_offset_t page = off; page < off + size; page += 0x4000) {
                int res = 0, dirty = 0, swapped = 0;
                for (vm_object_offset_t a = page; a < page + 0x4000 && a < off + size; a += 0x1000) {
                    int k = kpage[a >> 12];
                    res |= k & RES;
                    dirty |= (k & RES) && ((k & DIRTY) || ((k & WPMAPPED) && (k & MODIFIED)));
                    swapped |= !(k & RES) && (k & SWAPPED);
                }
                wr += !!res; wd += !!dirty; ws += !!swapped;
            }
            assert(r == wr && d == wd && sw == ws);
        }
    }
    /* one 4 KiB written in each of four 16 KiB pages: 4, not 1; all of one page: 1, not 4 */
    for (int k = 0; k < 32; k++) kpage[k] = 0;
    kpage[1] = kpage[5] = kpage[9] = kpage[13] = RES | DIRTY;
    kpage[16] = kpage[17] = kpage[18] = kpage[19] = RES | WPMAPPED | MODIFIED;
    uint64_t r, d, sw;
    assert(vm_object_get_user_page_counts(o, 0, 0x10000, &r, &d, &sw) == KERN_SUCCESS && r == 4 && d == 4 && !sw);
    assert(vm_object_get_user_page_counts(o, 0x10000, 0x4000, &r, NULL, NULL) == KERN_SUCCESS && r == 1);
    assert(vm_object_get_user_page_counts(VM_OBJECT_NULL, 0, 0x4000, &r, &d, &sw) == KERN_INVALID_ARGUMENT);
    return 0;
}
""".replace("@USER_COUNTS@", user_counts))
        advance = one(r"\n(\t\t\tcurr_s_offset \+= step;\n\t\t\tif \(\(curr_s_offset & effective_page_mask\) == 0\) \{\n\t\t\t\tinfo  \+= stride;\n\t\t\t\}\n)(?=\n\t\t\t/\*)")
        self._run_c(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096
#define PAGE_MAX_SHIFT 14
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define FALSE 0
typedef int boolean_t;
typedef unsigned int mach_msg_type_number_t;
typedef uint64_t vm_map_offset_t, vm_object_offset_t, vm_object_id_t;
typedef unsigned int os_ref_count_t;
typedef int vm_page_disposition_t;
@PARAMS@

/* sysctl: the oid an SYSCTL_PROC makes, and what the handler copies out */
struct oid { unsigned kind; void *arg1; int arg2; int (*handler)(void *, void *, int, void *); const char *fmt; };
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, void *req)
#define SYSCTL_PROC(parent, nbr, name, access, ptr, arg, handler, fmt, descr) \
    static const struct oid oid_##name = {(access), (ptr), (arg), (handler), (fmt)}
enum { CTLTYPE_INT = 2, CTLTYPE_QUAD = 4, CTLFLAG_RD = 0x80000000, CTLFLAG_LOCKED = 0x00800000 };
static uint64_t out_value;
static size_t out_len;
#define SYSCTL_OUT(req, p, len) ((void)(req), out_len = (len), memcpy(&out_value, (p), (len)), 0)
typedef uint64_t *scalable_counter_t;
static uint64_t counter_load(scalable_counter_t *c) { return **c; }
int user_pages_sysctl_handler SYSCTL_HANDLER_ARGS;
int scalable_counter_user_pages_sysctl_handler SYSCTL_HANDLER_ARGS;
@SYSCTL_MACROS@
@HANDLERS@
static unsigned int free_count = 0x2fffff;
static uint64_t swap_count = 0x500000003ull;
static uint64_t percpu = 0x10007, *purgeable = &percpu;
SYSCTL_USER_PAGES(_vm, page_free_count, free_count, "");
SYSCTL_USER_PAGES(_vm, pages_swap, swap_count, "");
SYSCTL_SCALABLE_COUNTER_USER_PAGES(_vm, page_purgeable_count, purgeable, "");

/* region walk: the extended counts of one entry, looked up per 4 KiB page */
struct vm_region_extended_info {
    unsigned int pages_resident, pages_shared_now_private, pages_swapped_out, pages_dirtied, pages_reusable;
};
typedef struct vm_region_extended_info *vm_region_extended_info_t;
#define VM_REGION_EXTENDED_INFO_COUNT 15
enum { RES = 1, DIRTY = 2, SWAPPED = 4, REUSABLE = 8, SHARED_NOW_PRIVATE = 16 };
static int kpage[256];                         /* the state of each 4 KiB page of the entry from va 0 */
static void look(vm_region_extended_info_t e, vm_map_offset_t va) {
    int k = kpage[va >> PAGE_SHIFT];
    e->pages_resident += !!(k & RES);
    e->pages_dirtied += !!(k & DIRTY);
    e->pages_swapped_out += !!(k & SWAPPED);
    e->pages_reusable += !!(k & REUSABLE);
    e->pages_shared_now_private += !!(k & SHARED_NOW_PRIVATE);
}
@FOLD@
static void region_walk(int effective_page_shift, vm_map_offset_t va, vm_object_offset_t offset,
    vm_object_offset_t range, vm_region_extended_info_t extended, mach_msg_type_number_t count) {
    int effective_page_size = 1 << effective_page_shift;
    vm_map_offset_t effective_page_mask = effective_page_size - 1, last_offset;
    int step_size;
#define vm_map_trunc_page(x, m) ((x) & ~(vm_map_offset_t)(m))
@STEP_SIZE@@TRUNC@
    struct vm_region_extended_info before = *extended;
@WALK_LOOP@
        look(extended, va);
@WALK_FOLD@
    }
}

/* page range query: one info per page of the caller's */
typedef struct { int disposition, ref_count; vm_object_id_t object_id; vm_object_offset_t offset; int depth; }
    vm_page_info_basic_data_t, *vm_page_info_basic_t;
typedef int vm_page_info_flavor_t;
#define VM_PAGE_INFO_BASIC 1
static void vm_map_page_info_populate(vm_page_info_flavor_t flavor, uintptr_t info_addr, vm_object_id_t object_id,
    vm_object_offset_t offset, os_ref_count_t ref_count, int depth, vm_page_disposition_t disp, boolean_t more_of_page) {
    vm_page_info_basic_t basic_info;
    switch (flavor) {
    case VM_PAGE_INFO_BASIC:
        basic_info = (vm_page_info_basic_t)info_addr;
@MORE@
        basic_info->disposition = disp;
        basic_info->ref_count = ref_count;
        basic_info->depth = depth;
        basic_info->object_id = object_id;
        basic_info->offset = offset;
        break;
    }
}
static void range_info(int effective_page_shift, int map_shift, vm_map_offset_t start, vm_map_offset_t end,
    vm_page_info_basic_data_t *out) {
    struct { int shift; } m = {map_shift}, *original_map = &m;
#define VM_MAP_PAGE_SHIFT(map) ((map)->shift)
    int effective_page_size = 1 << effective_page_shift;
    vm_map_offset_t effective_page_mask = effective_page_size - 1, step, curr_s_offset = start;
    char *info = (char *)out;
    size_t stride = sizeof(*out);
    vm_page_info_flavor_t flavor = VM_PAGE_INFO_BASIC;
@STEP@
    while (curr_s_offset < end) {
        int disposition = kpage[curr_s_offset >> PAGE_SHIFT];
        vm_map_page_info_populate(flavor, (uintptr_t)info, 7, curr_s_offset, 3, 0, disposition,
            @POPULATE_ARG@);
@ADVANCE@
    }
}

static void top(int effective_page_shift, unsigned *private_pages, unsigned *shared_pages) {
    struct { unsigned private_pages_resident, shared_pages_resident; } t = {*private_pages, *shared_pages}, *top = &t;
    int map = effective_page_shift;
#define vm_self_region_page_shift(m) (m)
@TOP@
    *private_pages = top->private_pages_resident;
    *shared_pages = top->shared_pages_resident;
}

int main(void) {
    assert(VM_USER_PAGES(0u) == 0 && VM_USER_PAGES(7u) == 1 && VM_USER_PAGES(8u) == 2);
    assert(VM_USER_PAGES_ROUND(0u) == 0 && VM_USER_PAGES_ROUND(1u) == 1 && VM_USER_PAGES_ROUND(5u) == 2);
    assert(VM_USER_PAGES(0xffffffffu) == 0x3fffffffu && VM_USER_PAGES(1ull << 40) == 1ull << 38);

    /* 32-bit counts read as unsigned int, 64-bit ones as quads; both in 16 KiB pages */
    assert(oid_page_free_count.kind == (CTLFLAG_RD | CTLFLAG_LOCKED | CTLTYPE_INT) && oid_page_free_count.arg2 == 4);
    assert(!strcmp(oid_page_free_count.fmt, "IU"));
    assert(oid_page_free_count.handler(0, oid_page_free_count.arg1, oid_page_free_count.arg2, 0) == 0);
    assert(out_len == 4 && (uint32_t)out_value == 0x2fffff >> 2);
    assert(oid_pages_swap.kind == (CTLFLAG_RD | CTLFLAG_LOCKED | CTLTYPE_QUAD) && !strcmp(oid_pages_swap.fmt, "QU"));
    assert(oid_pages_swap.handler(0, oid_pages_swap.arg1, oid_pages_swap.arg2, 0) == 0);
    assert(out_len == 8 && out_value == 0x500000003ull >> 2);
    assert(oid_page_purgeable_count.kind == (CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED));
    assert(oid_page_purgeable_count.handler(0, oid_page_purgeable_count.arg1, 0, 0) == 0);
    assert(out_len == 8 && out_value == 0x10007 >> 2);

    /* each 16 KiB page i of a 1 MiB entry has its own mix of 4 KiB pages */
    unsigned seed = 1;
    for (int k = 0; k < 256; k++) {
        seed = seed * 1103515245 + 12345;
        kpage[k] = (seed >> 16) % 5 ? 0 : (seed >> 20) & 31;
    }
    kpage[0] = kpage[1] = kpage[2] = kpage[3] = RES | DIRTY;           /* a page wholly resident */
    kpage[5] = RES; kpage[9] = RES; kpage[13] = RES; kpage[4] = kpage[6] = kpage[7] = 0;
    for (int k = 8; k < 16; k++) kpage[k] &= RES;
    for (vm_object_offset_t first = 0; first < 0x40000; first += 0x4000) {
        for (vm_object_offset_t range = 0x4000; first + range <= 0x100000; range += 0x14000) {
            for (int legacy = 0; legacy < 2; legacy++) {
                mach_msg_type_number_t count = legacy ? 9 : VM_REGION_EXTENDED_INFO_COUNT;
                struct vm_region_extended_info e = {0}, want = {0};
                region_walk(14, first, first, range, &e, count);
                for (vm_map_offset_t page = first; page < first + range; page += 0x4000) {
                    int any = 0;
                    for (int k = 0; k < 4; k++) any |= kpage[(page >> PAGE_SHIFT) + k];
                    want.pages_resident += !!(any & RES);
                    want.pages_dirtied += !!(any & DIRTY);
                    want.pages_swapped_out += !!(any & SWAPPED);
                    want.pages_shared_now_private += !!(any & SHARED_NOW_PRIVATE);
                    if (!legacy) want.pages_reusable += !!(any & REUSABLE);
                    else for (int k = 0; k < 4; k++) want.pages_reusable += !!(kpage[(page >> PAGE_SHIFT) + k] & REUSABLE);
                }
                assert(!memcmp(&e, &want, sizeof(e)));
                /* a caller of 4 KiB pages: each 4 KiB page, as before */
                struct vm_region_extended_info e4 = {0};
                region_walk(12, first, first, range, &e4, count);
                unsigned res4 = 0;
                for (vm_map_offset_t a = first; a < first + range; a += 0x1000) res4 += !!(kpage[a >> PAGE_SHIFT] & RES);
                assert(e4.pages_resident == res4);
            }
        }
    }
    struct vm_region_extended_info e = {0};
    region_walk(14, 0, 0, 0x4000, &e, VM_REGION_EXTENDED_INFO_COUNT);
    assert(e.pages_resident == 1 && e.pages_dirtied == 1);          /* four 4 KiB pages of one page: 1 */
    e = (struct vm_region_extended_info){0};
    region_walk(14, 0x4000, 0x4000, 0xc000, &e, VM_REGION_EXTENDED_INFO_COUNT);
    assert(e.pages_resident == 3);                       /* at least 4 KiB resident in each of 3 pages: 3, not 1 */

    /* page range: one entry per 16 KiB page, the union of its 4 KiB pages, the rest from the first of them */
    vm_page_info_basic_data_t info[64];
    memset(info, 0xa5, sizeof(info));
    range_info(14, 14, 0x8000, 0x8000 + 0x4000 * 60, info);
    for (int i = 0; i < 60; i++) {
        int any = 0;
        for (int k = 0; k < 4; k++) any |= kpage[8 + i * 4 + k];
        assert(info[i].disposition == any && info[i].ref_count == 3 && info[i].offset == 0x8000 + 0x4000ull * i);
    }
    assert(info[60].ref_count == (int)0xa5a5a5a5);
    /* a caller asking for 4 KiB pages, and one of 16 KiB looking at a map of 4 KiB pages: one look per entry */
    range_info(12, 14, 0, 0x10000, info);
    for (int i = 0; i < 16; i++) assert(info[i].disposition == kpage[i] && info[i].offset == 0x1000ull * i);
    range_info(14, 12, 0, 0x10000, info);
    for (int i = 0; i < 4; i++) assert(info[i].disposition == kpage[i * 4] && info[i].offset == 0x4000ull * i);

    /* top info: whole objects, rounded up to the caller's pages */
    unsigned priv = 5, shared = 0;
    top(14, &priv, &shared);
    assert(priv == 2 && shared == 0);
    priv = 4; shared = 9;
    top(14, &priv, &shared);
    assert(priv == 1 && shared == 3);
    priv = 5; shared = 9;
    top(12, &priv, &shared);
    assert(priv == 5 && shared == 9);
    return 0;
}
""".replace("@PARAMS@", params).replace("@SYSCTL_MACROS@", sysctl_macros).replace("@HANDLERS@", handlers)
           .replace("@FOLD@", fold).replace("@STEP_SIZE@", step_size).replace("@TRUNC@", trunc)
           .replace("@WALK_LOOP@", walk_loop).replace("@WALK_FOLD@", walk_fold).replace("@MORE@", more)
           .replace("@STEP@", step).replace("@POPULATE_ARG@", populate_call).replace("@ADVANCE@", advance)
           .replace("@TOP@", top))
    def test_paging_space_shortage_spares_the_bands_above_idle(self) -> None:
        """With swap full, jetsam answers as Apple's macOS kernel does: the idle band, then the no-paging-space action
        that kills the process holding more than half of the compressed memory. With paging space out (the compressor
        at its limit, or swap short with the compressor near it or pushing pages out to swap) and nobody above half,
        the process holding the most compressed memory goes, and only after three throttle periods with no kill of
        that kind and no fall in the compressed pages. A page shortage kills the largest footprint, at once with swap
        short and after a throttle period of shortage with swap to spare. After each such kill nothing more is done
        while the victim's memory comes back: up to a throttle period, until half of it is back, while the held pages
        keep falling. Pageout starvation is answered like paging space and an exhausted zone map takes one kill. Band
        order, which reaches loginwindow (160) and WindowServer (170) before a process started from ssh (180), is left
        for a page shortage with nobody else to kill. Runs memstat_pick_paging_space_action() as patch 0079 leaves
        it."""
        name = "0079-opd2515-macos-paging-space-jetsam.patch"
        patch = (XNU_DIR / name).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\+\+\+ b/(\S+)", patch, re.M), [
            "bsd/kern/kern_memorystatus.c", "bsd/kern/kern_memorystatus_internal.h",
            "bsd/kern/kern_memorystatus_policy.c", "bsd/kern/kern_proc.c",
            "osfmk/vm/vm_compressor.c", "osfmk/vm/vm_compressor_xnu.h", "osfmk/vm/vm_pageout.c",
        ])
        hunks = _patch_hunks(name)
        after = "".join(a for _, a in hunks)
        start = after.index("#define MEMSTAT_PAGING_SPACE_GRACE_PERIODS")
        helper = after[start:after.index("#endif /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */", start)]
        # the swapout mark of the small kernel address layout, whatever the host
        self.assertEqual(helper.count("#if defined(__arm64__) && !defined(ARM_LARGE_MEMORY)\n"), 1)
        helper = helper.replace("#if defined(__arm64__) && !defined(ARM_LARGE_MEMORY)\n", "#if 1\n")
        # memorystatus_pick_action() asks it before anything else of the jetsam configuration
        self.assertIn("#if CONFIG_JETSAM\n#if XNU_TARGET_OS_OSX\n\tmemorystatus_action_t paging_space_action;\n"
                      "\tif (memstat_pick_paging_space_action(state, &status, is_system_healthy, &paging_space_action, kill_cause)) {\n"
                      "\t\treturn paging_space_action;\n\t}\n#endif /* XNU_TARGET_OS_OSX */\n"
                      "\tif (status.msh_available_pages_below_soft || !is_system_healthy) {\n", after)
        # the no-paging-space action and its throttle are built for macOS on the jetsam configuration
        self.assertIn("memstat_perform_no_paging_space_action(memorystatus_kill_cause_t cause)\n{\n"
                      "#if !CONFIG_JETSAM || XNU_TARGET_OS_OSX\n", after)
        self.assertIn("#if !CONFIG_JETSAM || XNU_TARGET_OS_OSX\n/* The timestamp (MAS) of the last no paging space action */\n", after)
        self.assertIn("\tcase MEMORYSTATUS_KILL_LARGEST_COMPRESSED:\n\tcase MEMORYSTATUS_KILL_LARGEST_FOOTPRINT:\n"
                      "#if CONFIG_JETSAM && XNU_TARGET_OS_OSX\n\t\tkilled = memstat_kill_largest_process(state, kill_cause, "
                      "action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);\n", after)
        self.assertIn("    MEMORYSTATUS_KILL_LARGEST_COMPRESSED,", after)
        self.assertIn("    MEMORYSTATUS_KILL_LARGEST_FOOTPRINT,", after)
        self._run_c(r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define relaxed 0
#define release 0
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))
#define os_atomic_xchg(p, v, o) ({ __typeof__(*(p)) _old = *(p); *(p) = (v); _old; })
#define os_atomic_cmpxchg(p, e, v, o) ({ bool _ok = (*(p) == (e)); if (_ok) { *(p) = (v); } _ok; })
#define _Atomic
#define NSEC_PER_SEC 1000000000ull
typedef enum { MEMORYSTATUS_KILL_NONE, MEMORYSTATUS_KILL_IDLE, MEMORYSTATUS_NO_PAGING_SPACE,
               MEMORYSTATUS_KILL_LARGEST_COMPRESSED, MEMORYSTATUS_KILL_LARGEST_FOOTPRINT,
               MEMORYSTATUS_KILL_TOP_PROCESS } memorystatus_action_t;
enum { kMemorystatusKilledVMPageShortage = 2, kMemorystatusKilledVMCompressorSpaceShortage = 7,
       kMemorystatusKilledZoneMapExhaustion = 10, kMemorystatusKilledLowSwap = 18 };
#define atop_64(x) ((uint64_t)(x) >> 12)
static bool has_victim = true;                            /* what memstat_has_largest_victim() finds */
static unsigned largest_checks;
static bool memstat_has_largest_victim(bool by_footprint) {
    assert(by_footprint); largest_checks++; return has_victim;
}
uint32_t memorystatus_available_pages = 100000;
struct memorystatus_system_health_s {
    bool msh_available_pages_below_critical, msh_compressor_is_thrashing, msh_filecache_is_thrashing,
         msh_zone_map_is_exhausted, msh_pageout_starved, msh_compressor_exhausted, msh_compressor_low_on_space,
         msh_swap_exhausted, msh_swap_low_on_space;
};
typedef struct memorystatus_system_health_s *memorystatus_system_health_t;
typedef struct jetsam_state_s { bool limit_to_low_bands; } *jetsam_state_t;
static uint64_t clock_ns = 3600 * NSEC_PER_SEC;           /* mach time in ns */
static uint64_t mach_absolute_time(void) { return clock_ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static uint32_t idle_procs;
static uint32_t memstat_get_idle_proccnt(void) { return idle_procs; }
uint32_t c_segment_pages_compressed = 2500000;             /* compressed pages, swapped ones included */
#define compressed_pages c_segment_pages_compressed
static bool near_limit = true;                            /* in-core compressor at 98% of its limit or more */
static bool vm_compressor_low_on_space(void) { return near_limit; }
static bool pool_high = true;                             /* in-core compressor at vm_swap_high_pct or more */
static bool vm_compressor_incore_pool_high(void) { return pool_high; }
static bool memorystatus_pageout_starved;
static uint64_t last_no_space_action_ts;
static uint64_t no_paging_space_action_throttle_delay_ns = 5 * NSEC_PER_SEC;
static bool memorystatus_compressor_space_shortage;      /* set by a swap-in near the in-core limit */
static bool swap_active = true, swap_left_low = true;
#define VM_CONFIG_SWAP_IS_ACTIVE swap_active
static bool vm_swap_low_on_space(void) { return swap_left_low; }
""" + helper + r"""
static struct jetsam_state_s main_thread = { false }, helper_thread = { true };
static memorystatus_action_t action;
static uint32_t cause;
static bool pick_on(jetsam_state_t t, struct memorystatus_system_health_s s, bool healthy) {
    action = (memorystatus_action_t)-1; cause = 99;
    bool r = memstat_pick_paging_space_action(t, &s, healthy, &action, &cause);
    if (r && action == MEMORYSTATUS_NO_PAGING_SPACE) {
        last_no_space_action_ts = clock_ns;                  /* memstat_perform_no_paging_space_action() */
    }
    return r;
}
static bool pick(struct memorystatus_system_health_s s, bool healthy) { return pick_on(&main_thread, s, healthy); }
static void wait_s(uint64_t s) { clock_ns += s * NSEC_PER_SEC; }
static void wait_ms(uint64_t ms) { clock_ns += ms * 1000000ull; }
/* picks once a second for `seconds`; returns the second of the first kill of the largest, or 0 */
static uint64_t run(struct memorystatus_system_health_s s, uint64_t seconds, uint32_t fall_per_s) {
    for (uint64_t t = 1; t <= seconds; t++) {
        wait_s(1);
        compressed_pages -= fall_per_s;
        assert(pick(s, false));
        assert(action == MEMORYSTATUS_KILL_NONE || action == MEMORYSTATUS_NO_PAGING_SPACE ||
               action == MEMORYSTATUS_KILL_LARGEST_COMPRESSED);
        if (action == MEMORYSTATUS_KILL_LARGEST_COMPRESSED) {
            return t;
        }
    }
    return 0;
}
/* picks four times a second for `seconds`, every `nth` pick seeing `other`; returns the second of the first kill
   of the largest, or 0; a kill in band order fails */
static uint64_t run_mix(struct memorystatus_system_health_s s, struct memorystatus_system_health_s other,
                        uint64_t seconds, unsigned nth) {
    for (unsigned n = 1; n <= seconds * 4; n++) {
        wait_ms(250);
        assert(pick(n % nth ? s : other, false));
        assert(action != MEMORYSTATUS_KILL_TOP_PROCESS);
        if (action == MEMORYSTATUS_KILL_LARGEST_COMPRESSED) {
            return (n + 3) / 4;
        }
    }
    return 0;
}
int main(void) {
    /* both incidents: swap full ("swap_low": 1, "swap_exhausted": 1), the in-core limit near, no page shortage */
    struct memorystatus_system_health_s full = { .msh_compressor_low_on_space = true,
        .msh_swap_exhausted = true, .msh_swap_low_on_space = true };
    idle_procs = 60;
    assert(pick(full, false) && action == MEMORYSTATUS_KILL_IDLE && cause == kMemorystatusKilledVMCompressorSpaceShortage);
    idle_procs = 0;
    assert(pick(full, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
    wait_s(1);                                                   /* the victim is still exiting */
    assert(pick(full, false) && action == MEMORYSTATUS_KILL_NONE && cause == 0);
    wait_s(5);
    assert(pick(full, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
    /* swap alone: the cause is low swap; low swap with nothing else counts although the health check passes */
    struct memorystatus_system_health_s swap = { .msh_swap_exhausted = true, .msh_swap_low_on_space = true };
    idle_procs = 3;
    assert(pick(swap, false) && action == MEMORYSTATUS_KILL_IDLE && cause == kMemorystatusKilledLowSwap);
    struct memorystatus_system_health_s swap_low = { .msh_swap_low_on_space = true };
    assert(pick(swap_low, true) && action == MEMORYSTATUS_KILL_IDLE && cause == kMemorystatusKilledLowSwap);
    /* healthy, or short of something other than paging space: band order */
    struct memorystatus_system_health_s other = full;
    other.msh_swap_low_on_space = false;
    assert(!pick(other, true));
    struct memorystatus_system_health_s none = { 0 };
    assert(!pick(none, false));
    /* a page shortage with swap to spare: the pager gets a throttle period, then the largest footprint outside the
       session goes; band order only with nobody else left */
    wait_s(60);
    none.msh_available_pages_below_critical = true;
    unsigned checks = largest_checks;
    for (int n = 0; n <= 20; n++) {
        assert(pick(none, false) && action == MEMORYSTATUS_KILL_NONE && cause == 0);
        if (n < 20) wait_ms(250);
    }
    assert(largest_checks == checks);
    wait_ms(250);
    assert(pick(none, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT && cause == kMemorystatusKilledVMPageShortage);
    has_victim = false;
    assert(!pick(none, false));
    has_victim = true;
    /* the compressor short too, the shortage going on: no new wait */
    other = none; other.msh_compressor_low_on_space = true;
    wait_ms(250);
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    /* a shortage that comes back after more than a throttle period waits again */
    wait_s(6);
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);

    /* a page shortage with swap short: the largest footprint outside the session at once; band order only with
       nobody else left; the no-paging-space throttle plays no part */
    other = full; other.msh_available_pages_below_critical = true;
    struct memorystatus_system_health_s low_only = { .msh_swap_low_on_space = true,
        .msh_available_pages_below_critical = true };
    for (int i = 0; i < 2; i++) {
        wait_s(60);
        assert(pick(i ? low_only : other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT &&
               cause == kMemorystatusKilledVMPageShortage);
        has_victim = false;
        assert(!pick(i ? low_only : other, false));
        has_victim = true;
    }
    /* the victim, 9 GB, is off the lists at the kill and gives its pages back over 3 s while the shortage lasts:
       nothing is done while they come back, and the next one goes a second after they stop */
    const uint32_t victim = 9u << 18;                         /* 9 GB in 4 KiB pages */
    wait_s(60);
    compressed_pages = 2500000;
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    memstat_note_paging_space_kill();                         /* memstat_kill_largest_process() */
    checks = largest_checks;
    for (int n = 1; n <= 60; n++) {
        wait_ms(50);
        compressed_pages -= victim / 60 * 3 / 4; memorystatus_available_pages += victim / 60 / 4;
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE && cause == 0);
    }
    for (int n = 1; n <= 20; n++) {
        wait_ms(50);
        compressed_pages += 800;                              /* the other process grows */
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);
    }
    wait_ms(50);
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    assert(largest_checks == checks + 1);
    memorystatus_available_pages = 100000;
    /* a victim that gives nothing back: the next one goes a second after the kill */
    compressed_pages = 2500000;
    memstat_note_paging_space_kill();
    for (int n = 1; n <= 10; n++) {
        wait_ms(100);
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);
    }
    wait_ms(100);
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    /* one that stops giving back: a second after the last fall */
    memstat_note_paging_space_kill();
    for (int n = 1; n <= 10; n++) {
        wait_ms(100);
        compressed_pages -= 5000;
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);
    }
    for (int n = 1; n <= 10; n++) {
        wait_ms(100);
        compressed_pages += 3200;                             /* the other process grows */
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);
    }
    wait_ms(100);
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    /* one that gives back slowly: waited for a throttle period at most */
    compressed_pages = 2500000;
    memstat_note_paging_space_kill();
    for (int n = 1; n <= 50; n++) {
        wait_ms(100);
        compressed_pages -= 512;
        assert(pick(other, false) && action == MEMORYSTATUS_KILL_NONE);
    }
    wait_ms(100);
    compressed_pages -= 512;
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT);
    /* while a victim gives its pages back, paging space takes no action either, idle kills included */
    wait_s(60);
    compressed_pages = 2500000;
    idle_procs = 5;
    memstat_note_paging_space_kill();
    wait_ms(100);
    compressed_pages -= 20000;
    assert(pick(full, false) && action == MEMORYSTATUS_KILL_NONE);
    wait_ms(1100);
    assert(pick(full, false) && action == MEMORYSTATUS_KILL_IDLE);
    idle_procs = 0;
    /* a thread limited to the low bands leaves it to the main thread */
    checks = largest_checks;
    assert(pick_on(&helper_thread, other, false) && action == MEMORYSTATUS_KILL_NONE && largest_checks == checks);
    none = (struct memorystatus_system_health_s){ 0 };
    assert(!pick(none, false));
    /* pageout starvation or an exhausted zone map alone is left to the band order with its own cause */
    none.msh_pageout_starved = true;
    assert(!pick(none, false));
    none.msh_pageout_starved = false; none.msh_zone_map_is_exhausted = true;
    assert(!pick(none, false));
    /* an exhausted zone map with paging space short: one kill in band order with its own cause, which clears it */
    other = full; other.msh_zone_map_is_exhausted = true;
    assert(pick(other, false) && action == MEMORYSTATUS_KILL_TOP_PROCESS && cause == kMemorystatusKilledZoneMapExhaustion);
    /* pageout starvation with paging space short: the paging-space action, and the flag is cleared */
    wait_s(60);
    idle_procs = 0;
    memorystatus_pageout_starved = true;
    other = full; other.msh_pageout_starved = true;
    assert(pick(other, false) && action == MEMORYSTATUS_NO_PAGING_SPACE && !memorystatus_pageout_starved);
    /* a thread limited to the low bands takes no paging-space action and leaves the throttle alone */
    idle_procs = 0;
    wait_s(60);
    uint64_t before = last_no_space_action_ts;
    assert(pick_on(&helper_thread, full, false) && action == MEMORYSTATUS_KILL_NONE && last_no_space_action_ts == before);
    assert(pick(full, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);

    struct memorystatus_system_health_s out = full;
    out.msh_compressor_exhausted = true;

    /* one hog, killed by the no-paging-space action, frees its 36 GB over 40 s: nobody else is killed */
    idle_procs = 60;
    wait_s(60);
    compressed_pages = 2500000;
    assert(pick(out, false) && action == MEMORYSTATUS_NO_PAGING_SPACE && cause == kMemorystatusKilledVMCompressorSpaceShortage);
    memstat_note_paging_space_kill();                         /* no_paging_space_action() */
    assert(run(out, 40, 2500000 / 64 / 2 + 1) == 0);           /* a 64th every 2 s */
    /* it stops freeing: three throttle periods after the last fall, the largest holder goes */
    uint64_t t = run(out, 30, 0);
    assert(t > 15 && t <= 21);

    /* two hogs at 40%: nobody above half; the largest goes after three throttle periods, never sooner */
    wait_s(60);
    compressed_pages = 2500000;
    assert(pick(out, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
    t = run(out, 30, 0);
    assert(t > 15 && t <= 21);
    /* the victim frees its pages: no second kill while they fall */
    assert(run(out, 30, 2500000 / 64 / 2 + 1) == 0);
    /* small falls (a few daemons exiting) are no progress */
    t = run(out, 30, 100);
    assert(t > 15 && t <= 21);
    /* a victim stuck before freeing anything: the next kill waits three throttle periods again */
    t = run(out, 30, 0);
    assert(t > 15 && t <= 21);

    /* the compressor recovers with the memorystatus thread asleep; hours later it runs out again */
    wait_s(3 * 3600);
    compressed_pages = 2500000;
    assert(pick(out, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
    t = run(out, 30, 0);
    assert(t > 15 && t <= 21);
    /* picks that see the compressor with room for a moment do not start the wait again */
    wait_s(60);
    compressed_pages = 2500000;
    assert(pick(out, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
    struct memorystatus_system_health_s room = swap;           /* swap full, the compressor below its swapout mark */
    near_limit = false; pool_high = false;
    for (int i = 0; i < 3; i++) {
        wait_s(4);
        idle_procs = 0;
        assert(pick(room, false));
        near_limit = true; pool_high = true;
        assert(pick(out, false) && action != MEMORYSTATUS_KILL_LARGEST_COMPRESSED);
        near_limit = false; pool_high = false;
    }
    near_limit = true; pool_high = true;
    t = run(out, 30, 0);
    assert(t > 3 && t <= 9);
    /* with room for longer than the grace period, the next shortage waits three throttle periods again */
    near_limit = false; pool_high = false;
    for (int i = 0; i < 16; i++) {
        wait_s(1);
        assert(pick(room, false) && action != MEMORYSTATUS_KILL_LARGEST_COMPRESSED);
    }
    near_limit = true; pool_high = true;
    t = run(out, 30, 0);
    assert(t > 15 && t <= 21);

    /* swap full with the compressor pushing pages out to swap but well below its in-core limit (two hogs, data that
       compresses badly): the largest compressed goes three throttle periods in, idle daemons that relaunch or not */
    near_limit = false;
    for (int relaunch = 0; relaunch < 2; relaunch++) {
        wait_s(60);
        compressed_pages = 2500000;
        idle_procs = 0;
        assert(pick(swap, false) && action == MEMORYSTATUS_NO_PAGING_SPACE && cause == kMemorystatusKilledLowSwap);
        for (uint64_t s = 1; s <= 30; s++) {
            wait_s(1);
            compressed_pages += 3200;                         /* both still growing */
            idle_procs = relaunch ? 2 : 0;
            assert(pick(swap, false) && action != MEMORYSTATUS_KILL_TOP_PROCESS);
            if (action == MEMORYSTATUS_KILL_LARGEST_COMPRESSED) {
                assert(s > 15 && s <= 21 && cause == kMemorystatusKilledLowSwap);
                break;
            }
            assert(s < 21);
        }
    }
    /* swap full with the compressor below its swapout mark: nobody is killed, however long it lasts */
    pool_high = false;
    idle_procs = 0;
    for (uint64_t s = 1; s <= 120; s++) {
        wait_s(1);
        assert(pick(swap, false) && action != MEMORYSTATUS_KILL_LARGEST_COMPRESSED);
    }
    near_limit = true; pool_high = true;

    /* the count hovers at the in-core limit: picks see it at the limit or just below, swap full; the largest goes
       three throttle periods in, whichever the picks see */
    for (unsigned nth = 2; nth <= 10; nth++) {
        wait_s(60);
        compressed_pages = 2500000;
        assert(pick(out, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
        t = run_mix(out, full, 30, nth);
        assert(t > 15 && t <= 21);
        wait_s(60);
        assert(pick(full, false) && action == MEMORYSTATUS_NO_PAGING_SPACE);
        t = run_mix(full, out, 30, nth);
        assert(t > 15 && t <= 21);
    }

    /* pageout starvation every second while two hogs fill the compressor: no kill in band order, and the largest
       goes three throttle periods in */
    wait_s(60);
    compressed_pages = 2500000;
    for (uint64_t s = 1; s <= 30; s++) {
        wait_s(1);
        memorystatus_pageout_starved = true;              /* memorystatus_kill_on_vps_starvation() */
        struct memorystatus_system_health_s st = out;
        st.msh_pageout_starved = memorystatus_pageout_starved;
        assert(pick(st, false) && action != MEMORYSTATUS_KILL_TOP_PROCESS && !memorystatus_pageout_starved);
        if (action == MEMORYSTATUS_KILL_LARGEST_COMPRESSED) {
            assert(s > 15 && s <= 21);
            break;
        }
        assert(s < 21);
    }
    /* an exhausted zone map in the middle of it: one kill in band order, then the memorystatus thread clears the
       flag and the paging-space action goes on */
    struct memorystatus_system_health_s zm = out;
    zm.msh_zone_map_is_exhausted = true;
    unsigned band_kills = 0;
    for (int i = 0; i < 20; i++) {
        wait_s(1);
        assert(pick(zm, false));
        if (action == MEMORYSTATUS_KILL_TOP_PROCESS) {
            assert(cause == kMemorystatusKilledZoneMapExhaustion);
            band_kills++;
            zm.msh_zone_map_is_exhausted = false;         /* memorystatus_thread_internal() after the kill */
        }
    }
    assert(band_kills == 1);

    /* the compressor short of room: near its in-core limit with swap short or inactive, from the counters; a
       swap-in's request only wakes the thread and is taken as seen, so a request left after recovery counts nothing */
    near_limit = true; swap_left_low = true; memorystatus_compressor_space_shortage = true;
    assert(memstat_compressor_needs_room() && !memorystatus_compressor_space_shortage);
    swap_left_low = false;
    assert(!memstat_compressor_needs_room());
    swap_active = false;
    assert(memstat_compressor_needs_room());
    swap_active = true;
    near_limit = false; swap_left_low = true; memorystatus_compressor_space_shortage = true;
    assert(!memstat_compressor_needs_room() && !memorystatus_compressor_space_shortage);
    near_limit = false; swap_left_low = false; memorystatus_compressor_space_shortage = true;
    assert(!memstat_compressor_needs_room() && !memorystatus_compressor_space_shortage);
    return 0;
}
""")
        # The health check of macOS on the jetsam configuration takes compressor room from memstat_compressor_needs_room().
        self.assertIn("\tstatus->msh_compressor_low_on_space = memstat_compressor_needs_room();\n"
                      "#else /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */\n", after)
        # Sustained-pressure kills stay in the bands up to memstat_sustained_pressure_max_pri (the idle band).
        self.assertIn("#if CONFIG_JETSAM && XNU_TARGET_OS_OSX\n", after)
        self.assertIn("\t\tif (cause == kMemorystatusKilledSustainedPressure) {\n"
                      "\t\t\tmax_priority = memstat_sustained_pressure_max_pri;\n", after)
        # Half is of all compressed pages, swapped ones included, as the compressed size of a task counts them.
        self.assertIn("\tuint64_t compressed_pages = os_atomic_load(&c_segment_pages_compressed, relaxed);\n"
                      "#else /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */\n"
                      "\tuint64_t compressed_pages = vm_compressor_pages_compressed();\n", after)
        self.assertIn("\tif (nps.npcs_max_size > (compressed_pages * PAGE_SIZE_64 * 50ull) / 100ull) {\n", after)
        # A swap-in is not held up by a synchronous kill in band order on macOS.
        osx = after[after.index("#if CONFIG_FREEZE\n#if XNU_TARGET_OS_OSX\n"):after.index("#else /* XNU_TARGET_OS_OSX */")]
        self.assertIn("memorystatus_kill_on_VM_compressor_space_shortage(TRUE /* async */);", osx)
        self.assertNotIn("FALSE /* async */", osx)
        self.assertNotIn("goto ReTry", osx)
        self.assertIn("(!VM_CONFIG_SWAP_IS_ACTIVE || vm_swap_low_on_space())", osx)
        # The idle count and the kills limited to the idle band take the same processes: what Apple's macOS kernel
        # takes, settled in the idle band, not what memstat_kill_top_process() skips (idle victims still exiting).
        self.assertIn("\t\tif (memstat_proc_idle_killable_locked(p, now)) {\n\t\t\tcount++;\n", after)
        self.assertIn("#elif XNU_TARGET_OS_OSX\n\t\tif (max_priority == JETSAM_PRIORITY_IDLE && "
                      "!memstat_proc_idle_killable_locked(p, now)) {\n\t\t\tcontinue;\n\t\t}\n"
                      "#endif /* !CONFIG_JETSAM */\n", after)

    _LARGEST_VICTIM_STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define TRUE 1
#define PROC_NULL ((proc_t)0)
#define TASK_NULL ((task_t)0)
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define NSEC_PER_SEC 1000000000ull
#define JETSAM_PRIORITY_HOME 160
#define JETSAM_PRIORITY_EXECUTIVE 170
#define JETSAM_PRIORITY_IMPORTANT 180
#define P_MEMSTAT_ERROR 0x8
#define P_MEMSTAT_LOCKED 0x10
#define P_MEMSTAT_TERMINATED 0x20
#define P_MEMSTAT_INTERNAL 0x1000
#define P_MEMSTAT_SKIP 0x2000
#define MB (1ull << 20)
#define GB (1ull << 30)
#define atop_64(x) ((uint64_t)(x) >> 12)
typedef uint32_t memorystatus_kill_cause_t;
typedef struct task { uint64_t compressed, footprint; } *task_t;
typedef struct proc {
    const char *name; int32_t p_memstat_effectivepriority; uint32_t p_memstat_state; struct task task; int refs;
    int pid; uint64_t exit_left; uint32_t p_memstat_dirty; uint64_t p_memstat_prio_start;
} *proc_t;
typedef struct jetsam_state_s {
    uint32_t errors; bool post_snapshot; uint64_t memory_reclaimed; bool limit_to_low_bands;
} *jetsam_state_t;
typedef void *os_reason_t;
static uint64_t clock_ns = 3600 * NSEC_PER_SEC;           /* mach time in ns */
static uint64_t mach_absolute_time(void) { return clock_ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static uint64_t no_paging_space_action_throttle_delay_ns = 5 * NSEC_PER_SEC;
static struct proc procs[64];
static unsigned nprocs;
static proc_t memorystatus_get_first_proc_locked(unsigned int *i, int search) {
    (void)search; *i = 0; return nprocs ? &procs[0] : PROC_NULL;
}
static proc_t memorystatus_get_next_proc_locked(unsigned int *i, proc_t p, int search) {
    (void)p; (void)search; return ++*i < nprocs ? &procs[*i] : PROC_NULL;
}
static task_t proc_task(proc_t p) { return &p->task; }
static uint64_t get_task_compressed(task_t t) { return t->compressed; }
static uint64_t get_task_phys_footprint(task_t t) { return t->footprint; }
static int locked;
static void proc_list_lock(void) { assert(!locked); locked = 1; }
static void proc_list_unlock(void) { assert(locked); locked = 0; }
static bool proc_ref_fails;
static proc_t proc_ref(proc_t p, bool l) { assert(l && locked); if (proc_ref_fails) return PROC_NULL; p->refs++; return p; }
static void proc_rele(proc_t p) { p->refs--; }
static const char *proc_best_name(proc_t p) { return p->name; }
static int proc_getpid(proc_t p) { return p->pid; }
static unsigned memorystatus_jetsam_snapshot_count;
static void memorystatus_init_jetsam_snapshot_locked(void *a, int b) { (void)a; (void)b; memorystatus_jetsam_snapshot_count = 1; }
static bool memorystatus_should_post_snapshot(int32_t priority, memorystatus_kill_cause_t cause) { (void)priority; (void)cause; return true; }
static os_reason_t create_jetsam_reason(memorystatus_kill_cause_t cause) { (void)cause; return (os_reason_t)1; }
static void os_reason_free(os_reason_t r) { (void)r; }
#define memorystatus_log(...) printf(__VA_ARGS__)
static proc_t last_killed;
static unsigned kills;
static bool memorystatus_kill_proc(proc_t p, uint32_t cause, os_reason_t r, bool *killed, uint64_t *footprint) {
    (void)cause; (void)r;
    assert(!locked && (p->p_memstat_state & P_MEMSTAT_TERMINATED));
    last_killed = p; kills++; *killed = true; *footprint = p->task.footprint; return true;
}
void memstat_note_paging_space_kill(void);
bool memstat_has_largest_victim(bool by_footprint);
static int next_pid = 100;
static proc_t add(const char *name, int32_t prio, uint64_t compressed, uint64_t footprint, uint32_t state) {
    procs[nprocs] = (struct proc){ .name = name, .p_memstat_effectivepriority = prio, .p_memstat_state = state,
                                   .task = { compressed, footprint }, .pid = next_pid++ };
    return &procs[nprocs++];
}
static proc_t find(const char *name) {
    for (unsigned i = 0; i < nprocs; i++) if (!strcmp(procs[i].name, name)) return &procs[i];
    return PROC_NULL;
}
static void drop_at(unsigned i) {
    memmove(&procs[i], &procs[i + 1], (nprocs - i - 1) * sizeof(procs[0])); nprocs--;
}
static void drop(const char *name) { drop_at((unsigned)(find(name) - procs)); }
"""

    def _largest_victim_code(self) -> str:
        """The victim search and kill of patch 0079 (kern_memorystatus.c)."""
        after = "".join(a for _, a in _patch_hunks("0079-opd2515-macos-paging-space-jetsam.patch"))
        start = after.index("static bool\nmemstat_find_largest_victim_locked(")
        return after[start:after.index("#endif /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */", start)]

    def test_paging_space_kill_takes_the_largest_compressed_outside_the_session(self) -> None:
        """The kills for paging space take the process holding the most compressed memory, or the largest footprint
        for a page shortage, never loginwindow, WindowServer or a band above that of a shell. Each kill, and a victim
        found exiting on its own, is recorded for the wait while its memory comes back. Runs
        memstat_kill_largest_process() as patch 0079 leaves it, on a scripted process list."""
        func = self._largest_victim_code()
        self._run_c(self._LARGEST_VICTIM_STUBS + r"""
static unsigned notes;
void memstat_note_paging_space_kill(void) { assert(!locked); notes++; }
""" + func + r"""
int main(void) {
    struct jetsam_state_s st = { 0 };
    (void)no_paging_space_action_throttle_delay_ns;
    /* in band order, as memorystatus keeps the list */
    add("amfid", 0, 1 * MB, 2 * MB, 0);
    add("WebContents", 100, 3 * GB, 3 * GB + 500 * MB, 0);
    add("dasd", 140, 30 * MB, 40 * MB, 0);
    add("loginwindow", 160, 6 * GB, 6 * GB, 0);
    add("WindowServer", 170, 9 * GB, 10 * GB, 0);
    add("hog-a", 180, 7 * GB, 7 * GB + 100 * MB, 0);          /* two processes at 40% each, started from ssh */
    add("hog-b", 180, 8 * GB, 8 * GB + 100 * MB, 0);
    add("logd", 180, 15 * MB, 20 * MB, 0);
    add("telephony", 190, 10 * GB, 10 * GB, 0);
    add("launchd", 180, 12 * GB, 12 * GB, P_MEMSTAT_INTERNAL);
    assert(memstat_has_largest_victim(false) && memstat_has_largest_victim(true) && !locked);
    assert(memstat_kill_largest_process(&st, 7, false) && last_killed == find("hog-b"));
    assert(find("hog-b")->p_memstat_state & P_MEMSTAT_TERMINATED && find("hog-b")->refs == 0 && !locked);
    assert(st.post_snapshot && st.memory_reclaimed == 8 * GB + 100 * MB);
    assert(notes == 1);
    /* a killed process still on the list is not chosen again: the next largest is, as the wait is the picker's */
    assert(memstat_kill_largest_process(&st, 7, false) && last_killed == find("hog-a") && notes == 2);
    drop("hog-a"); drop("hog-b");
    /* WindowServer and loginwindow hold the most: the largest outside the session goes */
    assert(memstat_kill_largest_process(&st, 7, false) && last_killed == find("WebContents"));
    drop("WebContents");
    assert(memstat_kill_largest_process(&st, 7, false) && last_killed == find("dasd"));
    drop("dasd"); drop("logd"); drop("amfid");
    /* only processes it never chooses are left: nobody, which leaves band order to the caller */
    last_killed = PROC_NULL;
    unsigned n = notes;
    assert(!memstat_has_largest_victim(true) && !memstat_has_largest_victim(false));
    assert(!memstat_kill_largest_process(&st, 7, false) && last_killed == PROC_NULL && !locked && notes == n);
    /* a process with nothing compressed, or one in error or locked, is not chosen for paging space */
    add("idle-daemon", 0, 0, 1 * MB, 0);
    add("frozen", 40, 2 * GB, 2 * GB, P_MEMSTAT_LOCKED);
    add("in-exec", 40, 2 * GB, 2 * GB, P_MEMSTAT_ERROR);
    assert(!memstat_has_largest_victim(false));
    assert(!memstat_kill_largest_process(&st, 7, false) && last_killed == PROC_NULL);
    /* for a page shortage the footprint counts: the daemon goes */
    assert(memstat_has_largest_victim(true));
    assert(memstat_kill_largest_process(&st, 2, true) && last_killed == find("idle-daemon"));
    drop("idle-daemon"); drop("frozen"); drop("in-exec");

    /* by footprint: a process with much resident memory and little compressed goes before a compressed one */
    add("Xcode", 100, 100 * MB, 3 * GB, 0);
    add("hog", 180, 2 * GB, 2 * GB + 50 * MB, 0);
    assert(memstat_kill_largest_process(&st, 2, true) && last_killed == find("Xcode") && notes == n + 2);
    drop("Xcode"); drop("hog");
    /* a victim that cannot be referenced is exiting on its own: put in error, nobody is killed, and it is waited
       for */
    add("exiting", 100, 1 * GB, 1 * GB, 0);
    add("next", 100, 10 * MB, 20 * MB, 0);
    proc_ref_fails = true;
    last_killed = PROC_NULL;
    n = notes;
    assert(!memstat_kill_largest_process(&st, 2, true) && last_killed == PROC_NULL && st.errors == 1 && !locked);
    assert(find("exiting")->p_memstat_state & P_MEMSTAT_ERROR);
    assert(notes == n + 1);
    proc_ref_fails = false;
    assert(memstat_kill_largest_process(&st, 2, true) && last_killed == find("next"));
    return 0;
}
""")

    def test_two_hogs_with_swap_full_keep_the_session(self) -> None:
        """Two processes started from ssh (band 180) grow together with data that compresses badly, fill the 5 GiB of
        swap with nobody above half of the compressed memory, and the compressor, at about 90% of its in-core limit,
        takes the RAM until available pages fall below the critical mark. One of them is killed within three
        throttle periods of swap running short, or at once when the page shortage comes first; nobody is killed in
        band order, loginwindow (160) and WindowServer (170) live, and the other one is not killed while the first
        gives its memory back. A process killed by jetsam leaves the lists at the kill and its memory comes back over
        3 s. A page shortage with swap to spare (memory the compressor cannot take) kills the process that holds it
        after a throttle period, in band order nobody. Runs memstat_pick_paging_space_action() and
        memstat_kill_largest_process() as patch 0079 leaves them, on a simulated memory system."""
        name = "0079-opd2515-macos-paging-space-jetsam.patch"
        after = "".join(a for _, a in _patch_hunks(name))
        start = after.index("#define MEMSTAT_PAGING_SPACE_GRACE_PERIODS")
        helper = after[start:after.index("#endif /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */", start)]
        helper = helper.replace("#if defined(__arm64__) && !defined(ARM_LARGE_MEMORY)\n", "#if 1\n")
        func = self._largest_victim_code()
        self._run_c(self._LARGEST_VICTIM_STUBS + func + r"""
#define relaxed 0
#define release 0
#define acquire 0
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))
#define os_atomic_xchg(p, v, o) ({ __typeof__(*(p)) _old = *(p); *(p) = (v); _old; })
#define os_atomic_cmpxchg(p, e, v, o) ({ bool _ok = (*(p) == (e)); if (_ok) { *(p) = (v); } _ok; })
#define _Atomic
typedef enum { MEMORYSTATUS_KILL_NONE, MEMORYSTATUS_KILL_IDLE, MEMORYSTATUS_NO_PAGING_SPACE,
               MEMORYSTATUS_KILL_LARGEST_COMPRESSED, MEMORYSTATUS_KILL_LARGEST_FOOTPRINT,
               MEMORYSTATUS_KILL_TOP_PROCESS } memorystatus_action_t;
enum { kMemorystatusKilledVMPageShortage = 2, kMemorystatusKilledVMCompressorSpaceShortage = 7,
       kMemorystatusKilledZoneMapExhaustion = 10, kMemorystatusKilledLowSwap = 18 };
struct memorystatus_system_health_s {
    bool msh_available_pages_below_critical, msh_compressor_is_thrashing, msh_filecache_is_thrashing,
         msh_zone_map_is_exhausted, msh_pageout_starved, msh_compressor_exhausted, msh_compressor_low_on_space,
         msh_swap_exhausted, msh_swap_low_on_space;
};
typedef struct memorystatus_system_health_s *memorystatus_system_health_t;
static uint32_t memstat_get_idle_proccnt(void) {
    uint32_t n = 0;
    for (unsigned i = 0; i < nprocs; i++) {
        n += procs[i].p_memstat_effectivepriority == 0 && !(procs[i].p_memstat_state & P_MEMSTAT_INTERNAL);
    }
    return n;
}
uint32_t c_segment_pages_compressed;
uint32_t memorystatus_available_pages;
static bool near_limit, pool_high;
static bool vm_compressor_low_on_space(void) { return near_limit; }
static bool vm_compressor_incore_pool_high(void) { return pool_high; }
static bool memorystatus_pageout_starved;
static uint64_t last_no_space_action_ts;
static bool memorystatus_compressor_space_shortage;
#define VM_CONFIG_SWAP_IS_ACTIVE 1
static bool vm_swap_low_on_space(void) { return true; }
""" + helper + r"""
/* The tablet: 10.3 GiB of RAM, an in-core compressor limit of 2584058 pages, 5 GiB of swap filled from
   vm_swap_high_pct (60%) of that limit, a critical mark of about 100000 pages, data compressing to 90% of its size. */
#define STEP_MS 250
#define RAM_MB 10547
#define BASE_MB 2000                                      /* kernel, wired memory, the session's resident pages */
#define LIMIT_MB 10094
#define SWAP_MB 5120
#define CRITICAL_MB 400
#define PHYS_PCT 90
#define DRAIN_STEPS (3000 / STEP_MS)                      /* a killed process gives its memory back over 3 s */
static struct jetsam_state_s main_thread;
static unsigned band_kills, largest_kills, nps_kills, idle_kills, relaunch, steps, first_shortage, first_short, first_full;
static int32_t highest_band_killed = -1;
static uint64_t drain_compressed, drain_resident;          /* memory of killed processes not given back yet */
static unsigned drain_left;
static uint64_t sum(bool compressed) {
    uint64_t t = 0;
    for (unsigned i = 0; i < nprocs; i++) t += compressed ? procs[i].task.compressed : procs[i].task.footprint;
    return t;
}
static struct memorystatus_system_health_s health(bool *healthy) {
    uint64_t total = (sum(true) + drain_compressed) / MB, resident = (sum(false) - sum(true) + drain_resident) / MB;
    uint64_t swapped = total > LIMIT_MB * 60 / 100 ? total - LIMIT_MB * 60 / 100 : 0;
    if (swapped > SWAP_MB) swapped = SWAP_MB;
    uint64_t incore = total - swapped;
    int64_t available = (int64_t)RAM_MB - BASE_MB - (int64_t)(incore * PHYS_PCT / 100) - (int64_t)resident;
    struct memorystatus_system_health_s h = { 0 };
    c_segment_pages_compressed = (uint32_t)(total * 256);
    memorystatus_available_pages = available > 0 ? (uint32_t)(available * 256) : 0;
    near_limit = incore >= LIMIT_MB * 98 / 100;
    pool_high = incore >= LIMIT_MB * 60 / 100;
    h.msh_swap_exhausted = swapped >= SWAP_MB;
    h.msh_swap_low_on_space = swapped >= SWAP_MB * 7 / 8;
    h.msh_compressor_exhausted = incore >= LIMIT_MB;
    h.msh_compressor_low_on_space = near_limit && h.msh_swap_low_on_space;
    h.msh_available_pages_below_critical = available < CRITICAL_MB;
    *healthy = !(h.msh_available_pages_below_critical || h.msh_compressor_exhausted ||
                 h.msh_compressor_low_on_space || h.msh_swap_exhausted);
    return h;
}
/* a process killed: off the memorystatus lists at once (proc_prepareexit), its memory back over DRAIN_STEPS; launchd
   starts an idle daemon again */
static void gone(proc_t p) {
    drain_compressed += p->task.compressed;
    drain_resident += p->task.footprint - p->task.compressed;
    drain_left = DRAIN_STEPS;
    relaunch += p->p_memstat_effectivepriority == 0;
    drop_at((unsigned)(p - procs));
}
/* memstat_kill_top_process(): the lowest band first */
static void band_kill(void) {
    for (unsigned i = 0; i < nprocs; i++) {
        proc_t p = &procs[i];
        if (!(p->p_memstat_state & (P_MEMSTAT_TERMINATED | P_MEMSTAT_INTERNAL))) {
            printf("band kill %s (%d)\n", p->name, p->p_memstat_effectivepriority);
            highest_band_killed = MAX(highest_band_killed, p->p_memstat_effectivepriority);
            band_kills++;
            gone(p);
            return;
        }
    }
}
static bool is_hog(proc_t p) { return !strncmp(p->name, "hog", 3); }
static bool is_wired(proc_t p) { return !strncmp(p->name, "gpu", 3); }
/* one run of the memorystatus thread: picks until it takes no action */
static void jetsam_run(void) {
    for (int n = 0; ; n++) {
        assert(n < 64);                                       /* the thread does not spin */
        bool healthy;
        struct memorystatus_system_health_s h = health(&healthy);
        memorystatus_action_t action;
        uint32_t cause = 0;
        if (!memstat_pick_paging_space_action(&main_thread, &h, healthy, &action, &cause)) {
            if (healthy) return;
            band_kill();                                      /* the rest of memorystatus_pick_action() */
            continue;
        }
        switch (action) {
        case MEMORYSTATUS_KILL_NONE:
            return;
        case MEMORYSTATUS_KILL_IDLE:
            for (unsigned i = 0; i < nprocs; i++) {
                if (procs[i].p_memstat_effectivepriority == 0 && !(procs[i].p_memstat_state & P_MEMSTAT_INTERNAL)) {
                    gone(&procs[i]); idle_kills++;
                    break;
                }
            }
            break;
        case MEMORYSTATUS_NO_PAGING_SPACE: {
            last_no_space_action_ts = clock_ns;               /* memstat_perform_no_paging_space_action() */
            proc_t big = PROC_NULL;                           /* no_paging_space_action(): above half of all */
            for (unsigned i = 0; i < nprocs; i++) {
                if (!big || procs[i].task.compressed > big->task.compressed) big = &procs[i];
            }
            if (big && big->task.compressed / 4096 > c_segment_pages_compressed / 2) {
                printf("%.2f s: no-paging-space kill %s\n", steps * STEP_MS / 1000.0, big->name);
                memstat_note_paging_space_kill();   /* no_paging_space_action() */
                gone(big);
                nps_kills++;
            }
            break;
        }
        case MEMORYSTATUS_KILL_LARGEST_COMPRESSED:
        case MEMORYSTATUS_KILL_LARGEST_FOOTPRINT:
            assert(cause == (action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT ? kMemorystatusKilledVMPageShortage :
                             kMemorystatusKilledLowSwap));
            if (memstat_kill_largest_process(&main_thread, cause, action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT)) {
                printf("%.2f s: %s kill %s\n", steps * STEP_MS / 1000.0,
                       action == MEMORYSTATUS_KILL_LARGEST_FOOTPRINT ? "page-shortage" : "paging-space", last_killed->name);
                gone(last_killed);
                largest_kills++;
            }
            break;
        default:
            band_kill();
            break;
        }
    }
}
/* a step of 250 ms: the hogs grow, killed processes give their memory back, killed daemons are started again */
static void step(uint64_t grow_mb, uint64_t grow_full_mb) {
    bool healthy;
    struct memorystatus_system_health_s h = health(&healthy);
    for (; relaunch; relaunch--) add("idle-daemon", 0, 0, 1 * MB, 0);
    if (drain_left) {
        drain_compressed -= drain_compressed / drain_left;
        drain_resident -= drain_resident / drain_left;
        drain_left--;
    }
    for (unsigned i = 0; i < nprocs; i++) {
        proc_t p = &procs[i];
        uint64_t mb = h.msh_swap_exhausted ? grow_full_mb : grow_mb;
        if (is_hog(p)) {
            p->task.compressed += mb * MB; p->task.footprint += mb * MB;
        } else if (is_wired(p)) {
            p->task.footprint += grow_mb * MB;
        }
    }
    clock_ns += STEP_MS * 1000000ull;
    steps++;
    h = health(&healthy);
    if (h.msh_available_pages_below_critical && !first_shortage) first_shortage = steps;
    if (h.msh_swap_low_on_space && !first_short) first_short = steps;
    if (h.msh_swap_exhausted && !first_full) first_full = steps;
    jetsam_run();
}
static void boot(void) {
    nprocs = 0; band_kills = largest_kills = nps_kills = idle_kills = relaunch = 0;
    steps = first_shortage = first_short = first_full = 0;
    drain_compressed = drain_resident = 0; drain_left = 0;
    highest_band_killed = -1;
    clock_ns += 3600 * NSEC_PER_SEC;
    add("launchd", 0, 2 * MB, 20 * MB, P_MEMSTAT_INTERNAL);
    for (int i = 0; i < 8; i++) add("idle-daemon", 0, 0, 1 * MB, 0);
    for (int i = 0; i < 20; i++) add("daemon", 40, 1 * MB, 5 * MB, 0);
    add("Finder", 100, 20 * MB, 150 * MB, 0);
    add("coreaudiod", 120, 2 * MB, 12 * MB, 0);
    add("syslogd", 140, 1 * MB, 10 * MB, 0);
    add("loginwindow", 160, 5 * MB, 45 * MB, 0);
    add("WindowServer", 170, 40 * MB, 350 * MB, 0);
    add("sshd", 180, 1 * MB, 5 * MB, 0);
}
static void check_session(void) {
    assert(band_kills == 0 && highest_band_killed < 0);
    assert(find("loginwindow") && find("WindowServer") && find("Finder") && find("sshd"));
}
static unsigned hogs_left(void) { return (unsigned)(find("hog-c1") != PROC_NULL) + (unsigned)(find("hog-c2") != PROC_NULL); }
int main(void) {
    /* 128 MB/s each until swap is full, then slowed down to about 13 MB/s each by the paging, as on the tablet. Swap
       fills with the compressor near 60% of its limit; the largest compressed goes three throttle periods after swap
       ran short (7/8 used), before the RAM runs out. */
    boot();
    add("hog-c1", 180, 0, 64 * MB, 0);
    add("hog-c2", 180, 0, 64 * MB, 0);
    unsigned killed_at = 0;
    while (steps < 600 && !killed_at) {
        step(32, 3);
        if (hogs_left() < 2) killed_at = steps;
    }
    printf("swap short at %.2f s, full at %.2f s, killed at %.2f s, shortage at %.2f s\n", first_short * STEP_MS / 1000.0,
           first_full * STEP_MS / 1000.0, killed_at * STEP_MS / 1000.0, first_shortage * STEP_MS / 1000.0);
    assert(first_short && first_full && killed_at && largest_kills == 1 && nps_kills == 0 && idle_kills > 0);
    assert(killed_at > first_short + 15 * 1000 / STEP_MS && killed_at <= first_short + 21 * 1000 / STEP_MS);
    assert(!first_shortage || first_shortage > killed_at);
    check_session();
    /* the victim gives its memory back over 3 s; the other one lives on for 30 s more, swap no longer full */
    for (unsigned i = 0; i < 30 * 1000 / STEP_MS; i++) step(32, 3);
    assert(largest_kills == 1 && nps_kills == 0 && hogs_left() == 1);
    check_session();

    /* Without the slowdown, 128 MB/s each: the compressor takes the RAM 12 s after swap fills, before the grace is
       over. Available pages fall below the critical mark and the largest footprint goes at once; nobody else while
       it gives its memory back, though the shortage lasts until enough of it is back. */
    boot();
    add("hog-c1", 180, 0, 64 * MB, 0);
    add("hog-c2", 180, 0, 64 * MB, 0);
    killed_at = 0;
    while (steps < 600 && !killed_at) {
        step(32, 32);
        if (hogs_left() < 2) killed_at = steps;
    }
    printf("swap short at %.2f s, full at %.2f s, killed at %.2f s, shortage at %.2f s\n", first_short * STEP_MS / 1000.0,
           first_full * STEP_MS / 1000.0, killed_at * STEP_MS / 1000.0, first_shortage * STEP_MS / 1000.0);
    assert(first_full && first_shortage && killed_at == first_shortage && largest_kills == 1);
    assert(killed_at < first_short + 15 * 1000 / STEP_MS);
    check_session();
    for (unsigned i = 0; i < 20 * 1000 / STEP_MS; i++) step(32, 32);
    assert(largest_kills == 1 && nps_kills == 0 && hogs_left() == 1);
    check_session();

    /* Memory the compressor cannot take (wired, for the GPU) grows at 128 MB/s with swap empty: the page shortage
       gives the pager a throttle period, then the process holding it goes; nobody in band order. */
    boot();
    add("gpu-content", 100, 0, 64 * MB, 0);
    while (steps < 600 && find("gpu-content")) step(32, 32);
    printf("shortage at %.2f s, killed at %.2f s\n", first_shortage * STEP_MS / 1000.0, steps * STEP_MS / 1000.0);
    assert(first_shortage && !first_short && largest_kills == 1);
    assert(steps > first_shortage + 5 * 1000 / STEP_MS && steps <= first_shortage + 6 * 1000 / STEP_MS);
    check_session();
    for (unsigned i = 0; i < 20 * 1000 / STEP_MS; i++) step(32, 32);
    assert(largest_kills == 1);
    check_session();
    return 0;
}
""")

    def _idle_killable_code(self) -> str:
        """The idle-band eligibility of patch 0079 (kern_memorystatus.c)."""
        after = "".join(a for _, a in _patch_hunks("0079-opd2515-macos-paging-space-jetsam.patch"))
        start = after.index("static bool\nmemstat_proc_idle_killable_locked(")
        return after[start:after.index("#endif /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */", start)]

    def test_idle_kills_for_paging_space_spare_relaunched_daemons(self) -> None:
        """With swap full, an idle kill frees a MB or two and launchd starts a killed daemon again 100 to 500 ms later
        when work is waiting for it; on the tablet the memorystatus thread killed amfid, hidd, keybagd and some 30
        others about 140 times each in 35 s. An idle kill takes what Apple's macOS kernel takes from the idle band (a
        tracked, clean process that allows idle exit) and only once it has been there for the idle deferral time, so
        each daemon goes at most once in that time, more than a throttle period; a daemon that has not opted in to
        idle exit or is busy is never taken. The test C replay: two processes fill the 5 GiB of swap, the largest
        compressed goes three throttle periods in, nobody in band order, and once its memory is back and swap has room
        no idle kill follows, though a swap-in keeps setting memorystatus_compressor_space_shortage. Runs
        memstat_proc_idle_killable_locked(), memstat_pick_paging_space_action(), memstat_compressor_needs_room() and
        memstat_kill_largest_process() as patch 0079 leaves them, on a simulated memory system."""
        name = "0079-opd2515-macos-paging-space-jetsam.patch"
        after = "".join(a for _, a in _patch_hunks(name))
        start = after.index("#define MEMSTAT_PAGING_SPACE_GRACE_PERIODS")
        helper = after[start:after.index("#endif /* CONFIG_JETSAM && XNU_TARGET_OS_OSX */", start)]
        helper = helper.replace("#if defined(__arm64__) && !defined(ARM_LARGE_MEMORY)\n", "#if 1\n")
        self._run_c(self._LARGEST_VICTIM_STUBS + self._largest_victim_code() + r"""
/* xnu bsd/sys/proc.h and bsd/kern/kern_memorystatus_internal.h */
#define P_DIRTY_TRACK               0x00000001
#define P_DIRTY_ALLOW_IDLE_EXIT     0x00000002
#define P_DIRTY                     0x00000008
#define P_DIRTY_SHUTDOWN            0x00000010
#define P_DIRTY_TERMINATED          0x00000020
#define P_DIRTY_IM_NEW_HERE         0x00001000
#define P_DIRTY_IS_DIRTY            (P_DIRTY | P_DIRTY_SHUTDOWN)
static inline bool _memstat_proc_is_tracked(proc_t p) { return p->p_memstat_dirty & P_DIRTY_TRACK; }
static inline bool _memstat_proc_is_dirty(proc_t p) { return p->p_memstat_dirty & P_DIRTY_IS_DIRTY; }
static inline bool _memstat_proc_is_terminating(proc_t p) { return p->p_memstat_dirty & P_DIRTY_TERMINATED; }
static inline bool _memstat_proc_can_idle_exit(proc_t p) {
    return _memstat_proc_is_tracked(p) && (p->p_memstat_dirty & P_DIRTY_ALLOW_IDLE_EXIT);
}
static uint64_t memorystatus_sysprocs_idle_delay_time = 10 * NSEC_PER_SEC;   /* memstat_idle_deferral_time_s */
""" + self._idle_killable_code() + r"""
#define relaxed 0
#define release 0
#define acquire 0
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))
#define os_atomic_xchg(p, v, o) ({ __typeof__(*(p)) _old = *(p); *(p) = (v); _old; })
#define os_atomic_cmpxchg(p, e, v, o) ({ bool _ok = (*(p) == (e)); if (_ok) { *(p) = (v); } _ok; })
#define _Atomic
typedef enum { MEMORYSTATUS_KILL_NONE, MEMORYSTATUS_KILL_IDLE, MEMORYSTATUS_NO_PAGING_SPACE,
               MEMORYSTATUS_KILL_LARGEST_COMPRESSED, MEMORYSTATUS_KILL_LARGEST_FOOTPRINT,
               MEMORYSTATUS_KILL_TOP_PROCESS } memorystatus_action_t;
enum { kMemorystatusKilledVMPageShortage = 2, kMemorystatusKilledVMCompressorSpaceShortage = 7,
       kMemorystatusKilledZoneMapExhaustion = 10, kMemorystatusKilledLowSwap = 18 };
struct memorystatus_system_health_s {
    bool msh_available_pages_below_critical, msh_compressor_is_thrashing, msh_filecache_is_thrashing,
         msh_zone_map_is_exhausted, msh_pageout_starved, msh_compressor_exhausted, msh_compressor_low_on_space,
         msh_swap_exhausted, msh_swap_low_on_space;
};
typedef struct memorystatus_system_health_s *memorystatus_system_health_t;
/* memstat_get_idle_proccnt() of macOS on the jetsam configuration */
static uint32_t memstat_get_idle_proccnt(void) {
    uint32_t n = 0;
    for (unsigned i = 0; i < nprocs; i++) {
        n += procs[i].p_memstat_effectivepriority == 0 && memstat_proc_idle_killable_locked(&procs[i], clock_ns);
    }
    return n;
}
uint32_t c_segment_pages_compressed;
uint32_t memorystatus_available_pages = 512 * 256;        /* 2 GB, above the critical mark */
static bool near_limit, pool_high, swap_short;
static bool vm_compressor_low_on_space(void) { return near_limit; }
static bool vm_compressor_incore_pool_high(void) { return pool_high; }
static bool memorystatus_pageout_starved;
static uint64_t last_no_space_action_ts;
static bool memorystatus_compressor_space_shortage;
#define VM_CONFIG_SWAP_IS_ACTIVE 1
static bool vm_swap_low_on_space(void) { return swap_short; }
""" + helper + r"""
#define STEP_MS 50
#define POOL_MB 6056                                      /* vm_swap_high_pct (60%) of the in-core limit */
#define SWAP_MB 5120
#define NEAR_MB 9892                                      /* 98% of the in-core limit */
#define DRAIN_STEPS (3000 / STEP_MS)                      /* a killed process gives its memory back over 3 s */
#define NDAEMONS 30
static const char *daemon_names[NDAEMONS] = {
    "amfid", "hidd", "keybagd", "aslmanager", "corerepaird", "AppleCredentialManagerDaemon", "sandboxd",
    "photoanalysisd", "secinitd", "ctkd", "colorsyncd", "captiveagent", "ContextService", "APFSUserAgent", "feedbackd",
    "ospredictiond", "commerce", "fskit_helper", "BlueTool", "bootinstalld", "applekeystored", "writeconfig",
    "gamecontrollerd", "assessmentagent", "FindMyMacd", "ReportCrash", "powerexperienced", "systemsoundserverd",
    "wallpaperexportd", "filederivatived" };
static struct jetsam_state_s main_thread;
static uint64_t old_swap_mb;                              /* swap holding data of processes no longer growing */
static uint64_t drain_compressed;
static unsigned drain_left;
static uint64_t relaunch_at[NDAEMONS];                    /* when launchd starts a killed daemon again, or 0 */
static uint64_t last_kill[NDAEMONS];
static unsigned daemon_kills[NDAEMONS], idle_kills, band_kills, largest_kills, nps_actions;
static uint64_t min_gap_ns = ~0ull;
static uint32_t rng = 12345;
static unsigned rand_ms(unsigned lo, unsigned hi) { rng = rng * 1103515245u + 12345u; return lo + (rng >> 16) % (hi - lo + 1); }
static int daemon_index(proc_t p) {
    for (int d = 0; d < NDAEMONS; d++) if (!strcmp(p->name, daemon_names[d])) return d;
    return -1;
}
static uint64_t compressed_mb(void) {
    uint64_t t = old_swap_mb + drain_compressed / MB;
    for (unsigned i = 0; i < nprocs; i++) t += procs[i].task.compressed / MB;
    return t;
}
/* memstat_evaluate_health_conditions() and memstat_is_system_healthy() of macOS on the jetsam configuration */
static struct memorystatus_system_health_s health(bool *healthy) {
    uint64_t total = compressed_mb(), swapped = total > POOL_MB ? total - POOL_MB : 0;
    if (old_swap_mb > swapped) swapped = old_swap_mb;
    if (swapped > SWAP_MB) swapped = SWAP_MB;
    uint64_t incore = total - swapped;
    struct memorystatus_system_health_s h = { 0 };
    c_segment_pages_compressed = (uint32_t)(total * 256);
    near_limit = incore >= NEAR_MB;
    pool_high = incore >= POOL_MB;
    h.msh_swap_exhausted = swapped >= SWAP_MB;
    h.msh_swap_low_on_space = swap_short = swapped >= SWAP_MB * 7 / 8;
    h.msh_compressor_low_on_space = memstat_compressor_needs_room();
    *healthy = !(h.msh_compressor_exhausted || h.msh_compressor_low_on_space || h.msh_swap_exhausted);
    return h;
}
static void gone(proc_t p) {
    int d = daemon_index(p);
    if (d >= 0) {
        relaunch_at[d] = clock_ns + rand_ms(100, 500) * 1000000ull;
    }
    drain_compressed += p->task.compressed;
    drain_left = DRAIN_STEPS;
    drop_at((unsigned)(p - procs));
}
static void idle_kill(void) {
    for (unsigned i = 0; i < nprocs; i++) {
        proc_t p = &procs[i];
        if (p->p_memstat_effectivepriority == 0 && memstat_proc_idle_killable_locked(p, clock_ns)) {
            int d = daemon_index(p);
            assert(d >= 0);                               /* the untracked and the busy daemon stay */
            if (last_kill[d] && clock_ns - last_kill[d] < min_gap_ns) min_gap_ns = clock_ns - last_kill[d];
            last_kill[d] = clock_ns;
            daemon_kills[d]++;
            idle_kills++;
            gone(p);
            return;
        }
    }
    assert(0);                                            /* the idle count saw somebody */
}
/* one run of the memorystatus thread: picks until it takes no action */
static void jetsam_run(void) {
    for (int n = 0; ; n++) {
        assert(n < 2 * NDAEMONS);                         /* the thread does not spin */
        bool healthy;
        struct memorystatus_system_health_s h = health(&healthy);
        memorystatus_action_t action;
        uint32_t cause = 0;
        if (!memstat_pick_paging_space_action(&main_thread, &h, healthy, &action, &cause)) {
            assert(healthy);                              /* nothing for band order */
            return;
        }
        switch (action) {
        case MEMORYSTATUS_KILL_NONE:
            return;
        case MEMORYSTATUS_KILL_IDLE:
            idle_kill();
            break;
        case MEMORYSTATUS_NO_PAGING_SPACE:
            last_no_space_action_ts = clock_ns;           /* nobody above half */
            nps_actions++;
            return;
        case MEMORYSTATUS_KILL_LARGEST_COMPRESSED:
            assert(memstat_kill_largest_process(&main_thread, cause, false));
            printf("%s killed\n", last_killed->name);
            gone(last_killed);
            largest_kills++;
            break;
        default:
            band_kills++;
            return;
        }
    }
}
static void spawn(int d, uint64_t at) {
    proc_t p = add(daemon_names[d], 0, 0, 2 * MB, 0);
    p->p_memstat_dirty = P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY_IM_NEW_HERE;
    p->p_memstat_prio_start = at;
}
/* a step of 50 ms: the hogs grow, killed processes give their memory back, launchd starts killed daemons again,
   a swap-in near the in-core limit sets the shortage flag, and the memorystatus thread runs */
static void step(uint64_t grow_kb, bool swapin_requests) {
    clock_ns += STEP_MS * 1000000ull;
    for (int d = 0; d < NDAEMONS; d++) {
        if (relaunch_at[d] && relaunch_at[d] <= clock_ns) {
            spawn(d, relaunch_at[d]);
            relaunch_at[d] = 0;
        }
    }
    if (drain_left) {
        drain_compressed -= drain_compressed / drain_left;
        drain_left--;
    }
    for (unsigned i = 0; i < nprocs; i++) {
        if (!strncmp(procs[i].name, "hog", 3)) procs[i].task.compressed += grow_kb * 1024;
    }
    if (swapin_requests) memorystatus_compressor_space_shortage = true;
    jetsam_run();
}
static void boot(void) {
    nprocs = 0; idle_kills = band_kills = largest_kills = nps_actions = 0; old_swap_mb = 0;
    drain_compressed = 0; drain_left = 0; min_gap_ns = ~0ull;
    clock_ns += 3600 * NSEC_PER_SEC;
    memset(relaunch_at, 0, sizeof(relaunch_at)); memset(last_kill, 0, sizeof(last_kill));
    memset(daemon_kills, 0, sizeof(daemon_kills));
    add("launchd", 0, 2 * MB, 20 * MB, P_MEMSTAT_INTERNAL);
    for (int d = 0; d < NDAEMONS; d++) spawn(d, clock_ns - 120 * NSEC_PER_SEC);  /* idle for two minutes */
    add("untracked-daemon", 0, 0, 1 * MB, 0)->p_memstat_dirty = 0;
    add("busy-daemon", 0, 0, 1 * MB, 0)->p_memstat_dirty = P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY;
    for (int i = 0; i < 20; i++) add("daemon", 40, 1 * MB, 5 * MB, 0);
    add("Finder", 100, 20 * MB, 150 * MB, 0);
    add("loginwindow", 160, 5 * MB, 45 * MB, 0);
    add("WindowServer", 170, 40 * MB, 350 * MB, 0);
    add("sshd", 180, 1 * MB, 5 * MB, 0);
}
static void check_session(void) {
    assert(band_kills == 0);
    assert(find("loginwindow") && find("WindowServer") && find("Finder") && find("sshd"));
    assert(find("untracked-daemon") && find("busy-daemon"));
}
int main(void) {
    /* who qualifies */
    struct proc t = { .name = "t", .p_memstat_dirty = P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT };
    uint64_t now = 7200 * NSEC_PER_SEC;
    t.p_memstat_prio_start = now - 10 * NSEC_PER_SEC;
    assert(memstat_proc_idle_killable_locked(&t, now));
    t.p_memstat_prio_start = now - 10 * NSEC_PER_SEC + 1;
    assert(!memstat_proc_idle_killable_locked(&t, now));
    t.p_memstat_prio_start = now + NSEC_PER_SEC;              /* entered the band after the caller read the clock */
    assert(!memstat_proc_idle_killable_locked(&t, now));
    t.p_memstat_prio_start = 0;
    uint32_t never[] = { 0, P_DIRTY_TRACK, P_DIRTY_ALLOW_IDLE_EXIT, P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY,
        P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY_SHUTDOWN, P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY_TERMINATED };
    for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
        t.p_memstat_dirty = never[i];
        assert(!memstat_proc_idle_killable_locked(&t, now));
    }
    t.p_memstat_dirty = P_DIRTY_TRACK | P_DIRTY_ALLOW_IDLE_EXIT | P_DIRTY_IM_NEW_HERE;
    assert(memstat_proc_idle_killable_locked(&t, now));
    uint32_t skipped[] = { P_MEMSTAT_ERROR, P_MEMSTAT_TERMINATED, P_MEMSTAT_SKIP, P_MEMSTAT_LOCKED };
    for (unsigned i = 0; i < 4; i++) {
        t.p_memstat_state = skipped[i];
        assert(!memstat_proc_idle_killable_locked(&t, now));
    }

    /* Swap full of data of processes that no longer grow, the compressor below its swapout mark: paging space is
       short for a minute with nobody to kill for it. The daemons go in the first pass and then at most once in the
       idle deferral time each, however fast launchd starts them again. */
    boot();
    old_swap_mb = SWAP_MB;
    for (unsigned s = 0; s < 60 * 1000 / STEP_MS; s++) step(0, false);
    printf("long shortage: %u idle kills, closest kills of one daemon %.2f s apart, %u no-paging-space actions\n",
           idle_kills, min_gap_ns / 1e9, nps_actions);
    for (int d = 0; d < NDAEMONS; d++) assert(daemon_kills[d] >= 1 && daemon_kills[d] <= 7);
    assert(min_gap_ns >= no_paging_space_action_throttle_delay_ns && min_gap_ns >= memorystatus_sysprocs_idle_delay_time);
    assert(idle_kills <= NDAEMONS * 7 && largest_kills == 0 && nps_actions > 0);
    check_session();

    /* Test C: two processes started from ssh fill swap and grow on at 13 MB/s each with the compressor pushing pages
       out to swap below its in-core limit. The idle kills keep to the same limit; the largest compressed goes three
       throttle periods after paging space ran out, nobody in band order. */
    boot();
    add("hog-c1", 180, 5600 * MB, 5650 * MB, 0);
    add("hog-c2", 180, 5650 * MB, 5700 * MB, 0);
    unsigned s = 0;
    while (largest_kills == 0 && s < 60 * 1000 / STEP_MS) {
        step(13 * 1024 * STEP_MS / 1000, false);
        s++;
    }
    printf("test C: hog killed at %.2f s after %u idle kills, closest kills of one daemon %.2f s apart\n",
           s * STEP_MS / 1000.0, idle_kills, min_gap_ns / 1e9);
    assert(largest_kills == 1 && !find("hog-c2") && find("hog-c1"));
    assert(s > 15 * 1000 / STEP_MS && s <= 21 * 1000 / STEP_MS);
    for (int d = 0; d < NDAEMONS; d++) assert(daemon_kills[d] >= 1 && daemon_kills[d] <= 3);
    assert(min_gap_ns >= no_paging_space_action_throttle_delay_ns);
    check_session();
    /* Its memory comes back over 3 s and the other one stops growing: swap has room and the compressor is far from
       its limit, while swap-ins keep setting the shortage flag. No idle kill, no other kill, and the system counts
       as healthy. */
    for (unsigned i = 0; i < 4000 / STEP_MS; i++) step(0, false);
    bool healthy;
    (void)health(&healthy);
    assert(healthy && !swap_short);
    unsigned idle_before = idle_kills, nps_before = nps_actions;
    for (unsigned i = 0; i < 60 * 1000 / STEP_MS; i++) {
        step(0, true);
        (void)health(&healthy);
        assert(healthy && !memorystatus_compressor_space_shortage);
    }
    printf("after recovery: %u idle kills, %u no-paging-space actions\n", idle_kills - idle_before, nps_actions - nps_before);
    assert(idle_kills == idle_before && nps_actions == nps_before && largest_kills == 1 && find("hog-c1"));
    check_session();
    return 0;
}
""")

    def test_pressure_level_follows_swap_use(self) -> None:
        """The pressure level reaches warning and critical while the compressor fills the 5 GiB of swap, and comes down
        only below lower marks or once the compressor stops swapping out; old data in swap is no pressure. Runs the
        compressor branches of the four VM_PRESSURE_* transitions as patch 0079 leaves them."""
        name = "0079-opd2515-macos-paging-space-jetsam.patch"
        hunks = [a for _, a in _patch_hunks(name) if "vm_pressure_swap_used_pct" in a]
        helper = hunks[0]
        helper = helper[helper.index("#define VM_PRESSURE_SWAP_WARNING_PCT"):helper.index("#endif /* XNU_TARGET_OS_OSX")]
        bodies = []
        for fn, mark in (("VM_PRESSURE_NORMAL_TO_WARNING", "SWAP_WARNING_PCT)"),
                         ("VM_PRESSURE_WARNING_TO_CRITICAL", "SWAP_CRITICAL_PCT)"),
                         ("VM_PRESSURE_WARNING_TO_NORMAL", "SWAP_WARNING_TO_NORMAL_PCT)"),
                         ("VM_PRESSURE_CRITICAL_TO_WARNING", "SWAP_CRITICAL_TO_WARNING_PCT)")):
            (hunk,) = [h for h in hunks[1:] if mark in h]
            body = hunk[hunk.index("} else {\n") + len("} else {\n"):hunk.rindex("\t}\n}")]
            bodies.append(f"static boolean_t {fn}(void) {{\n{body}}}\n")
        # vm_pageout.c reaches the pool test of vm_compressor.c
        after = "".join(a for _, a in _patch_hunks(name))
        self.assertIn("bool\nvm_compressor_incore_pool_at_pct(uint32_t pct)\n", after)
        self.assertIn("extern bool vm_compressor_incore_pool_at_pct(uint32_t pct);\n", after)
        self._run_c(r"""
#define XNU_TARGET_OS_OSX 1
#ifndef __arm64__
#define __arm64__ 1
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef int boolean_t;
#define TRUE 1
#define FALSE 0
#define GiB (1ull << 30)
static bool swap_active = true;
#define VM_CONFIG_SWAP_IS_ACTIVE (swap_active)
static uint32_t vm_swap_high_pct = 75;                         /* 12 GB of RAM */
static uint32_t pool_pct = 75;                                 /* in-core pool, % of its limit */
static bool vm_compressor_incore_pool_at_pct(uint32_t pct) { return pool_pct >= pct; }
static uint64_t used, created = 5 * GiB;
static uint64_t vm_swap_get_used_space(void) { return used; }
static uint64_t vm_swap_get_total_space(void) { return created; }
static uint64_t vm_swap_get_max_configured_space(void) { return 5 * GiB; }
static bool compressor_low;
static bool vm_compressor_low_on_space(void) { return compressor_low; }
static unsigned int AVAILABLE_NON_COMPRESSED_MEMORY = 1800000;   /* pages free, active and inactive in both incidents */
#define VM_PAGE_COMPRESSOR_COMPACT_THRESHOLD 300000
#define VM_PAGE_COMPRESSOR_SWAP_UNTHROTTLE_THRESHOLD 200000
""" + helper + r"""
uint64_t vm_swapfile_last_failed_to_create_ts, vm_swapfile_last_successful_create_ts = 1;
""" + "".join(bodies) + r"""
static void set_pct(unsigned pct) { used = 5 * GiB * pct / 100; }
int main(void) {
    /* vm_pressure_response() never sees a state that moves the level both ways */
    for (pool_pct = 0; pool_pct <= 100; pool_pct++) {
        for (unsigned pct = 0; pct <= 100; pct++) {
            set_pct(pct);
            assert(!(VM_PRESSURE_NORMAL_TO_WARNING() && VM_PRESSURE_WARNING_TO_NORMAL()));
            assert(!(VM_PRESSURE_WARNING_TO_CRITICAL() && VM_PRESSURE_CRITICAL_TO_WARNING()));
        }
    }
    /* a hog fills swap with the compressor swapping out at vm_swap_high_pct */
    pool_pct = 75;
    set_pct(49); assert(!VM_PRESSURE_NORMAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_CRITICAL());
    set_pct(50); assert(VM_PRESSURE_NORMAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_CRITICAL());
    set_pct(80); assert(VM_PRESSURE_WARNING_TO_CRITICAL());
    set_pct(75); assert(!VM_PRESSURE_WARNING_TO_NORMAL() && !VM_PRESSURE_CRITICAL_TO_WARNING());
    set_pct(69); assert(VM_PRESSURE_CRITICAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_NORMAL());
    set_pct(45); assert(!VM_PRESSURE_WARNING_TO_NORMAL());
    set_pct(39); assert(VM_PRESSURE_WARNING_TO_NORMAL());
    /* the pool wobbles under the swapout mark while the swapper works: the level holds */
    set_pct(85); pool_pct = 70;
    assert(!VM_PRESSURE_CRITICAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_NORMAL());
    assert(!VM_PRESSURE_NORMAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_CRITICAL());
    /* the hog is gone and the pool has emptied, with its neighbours' old pages still in swap: down at once */
    pool_pct = 30;
    assert(VM_PRESSURE_CRITICAL_TO_WARNING() && VM_PRESSURE_WARNING_TO_NORMAL());
    /* old data in swap with lots of free memory: no warning, so no sustained-pressure kills after 600 s */
    set_pct(95); pool_pct = 20;
    assert(!VM_PRESSURE_NORMAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_CRITICAL());
    /* a swap file could not be made: the share is of the swap files made so far */
    pool_pct = 75; created = 2 * GiB; used = 17 * GiB / 10;
    assert(!VM_PRESSURE_NORMAL_TO_WARNING());
    vm_swapfile_last_failed_to_create_ts = 2;
    assert(VM_PRESSURE_WARNING_TO_CRITICAL());
    created = 0; used = 0;
    assert(!VM_PRESSURE_NORMAL_TO_WARNING() && VM_PRESSURE_WARNING_TO_NORMAL());
    vm_swapfile_last_failed_to_create_ts = 0; created = 5 * GiB;
    /* without swap the thresholds of AVAILABLE_NON_COMPRESSED_MEMORY decide alone */
    swap_active = false; used = 5 * GiB;
    assert(!VM_PRESSURE_NORMAL_TO_WARNING() && !VM_PRESSURE_WARNING_TO_CRITICAL() && VM_PRESSURE_WARNING_TO_NORMAL());
    compressor_low = true;
    assert(VM_PRESSURE_WARNING_TO_CRITICAL());
    return 0;
}
""")

    def test_file_table_size(self) -> None:
        board = tomllib.loads((BOARD_DIR / "board.toml").read_text(encoding="utf-8"))
        size = board["adt"]["defaults"]["u32"]["kern.maxvnodes"]
        self.assertGreater(size, 60000)  # the files of the measurement that board.toml names fit
        # Apple's rule in bsd/dev/unix_startup.c, for the 10.31 GiB that macOS has here, is the most the table may take.
        self.assertLessEqual(size, int(10.31 * 2**30) // 65536 + 1024)


if __name__ == "__main__":
    unittest.main(verbosity=2)
