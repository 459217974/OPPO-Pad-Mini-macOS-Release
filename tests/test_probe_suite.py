#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/probe_suite.py and scripts/probes/suites/*.suite."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import probe_suite as ps


class ProbeSuiteTests(unittest.TestCase):
    def test_all_builtin_suites_resolve_and_compile_cleanly(self) -> None:
        suites = ps.list_suites()
        names = {s.name for s in suites}
        for expected in ("smoke", "kernel_smoke", "net", "display_ui", "power", "media", "peripherals", "full"):
            self.assertIn(expected, names)

        with tempfile.TemporaryDirectory(prefix="opd-suite-test-") as td:
            for spec in suites:
                out_steps = Path(td) / f"{spec.name}.steps"
                manifest = ps.compile_suite(spec.name, out_steps, disarm_autoreset=True)
                self.assertEqual(manifest["suite"], spec.name)
                self.assertEqual(manifest["probe_count"], len(spec.probes))
                self.assertGreater(len(manifest["fail_regexes"]), 0)
                compiled = out_steps.read_text(encoding="utf-8")
                self.assertIn("bootguard autoreset off", compiled)
                self.assertIn("@fail-regex ", compiled)
                # Ensure inline @on-fail/@always directives from autorotate_s2 never leak into main body
                main_part = compiled.split("@on-fail", 1)[0]
                self.assertNotIn("@always ", main_part)
                self.assertNotIn("@on-fail ", main_part)

    def test_awdl_requires_clean_snapshots_on_both_sides_of_wake(self) -> None:
        # Opd2515ThermalPower.cpp dumpSysSnap ends the line with smmu_err=%u.
        prefix = (
            "[net] awdl0 (AWDL): en=1\n[bt] ble_madv: enSlots=1\n[wifi] state=6\n"
            "[awdl] stats: rx_psf=3\n[awdl] === AWDL Peers: 1 active ===\n"
        )
        wake = "[pm] sleep WAKE OK dur=6s sleep_mw=116\n[awdl] stats: rx_psf=4\n"
        snap = "[sys] snap: uptime_ms=12345 cb0_fsr=0x0"
        clean = snap + " smmu_err=0\n"
        fault = snap + " smmu_err=2\n"
        with tempfile.TemporaryDirectory(prefix="opd-suite-awdl-") as td:
            root = Path(td)
            suite = root / "awdl.suite"
            suite.write_text("wifi_awdl\n")
            manifest = ps.compile_suite(str(suite), root / "awdl.steps")
            log = root / "awdl.log"
            marker = manifest["probes"][0]["marker"]
            for before, after, expected in [
                (clean, clean, "PASS"),
                (clean, fault, "FAIL"),
                (fault, clean, "FAIL"),
                (clean, "", "FAIL"),
                ("", clean, "FAIL"),
                (clean + clean, "", "FAIL"),
                ("", clean + clean, "FAIL"),
                (clean, snap + "\n[sys] health: smmu_err=0\n", "FAIL"),
                (clean, snap + " smmu_err=01\n", "FAIL"),
                (clean, fault + clean, "FAIL"),
                (fault + clean, clean, "FAIL"),
            ]:
                with self.subTest(before=before, after=after):
                    window = prefix + before + wake + after
                    log.write_text(f"{clean}[bench] BEGIN {marker}\n{window}[bench] END {marker}\n{clean}")
                    report = ps.summarize_suite_log(Path(manifest["manifest_path"]), log)
                    self.assertEqual(report["overall"], expected, report)

            # Without bench markers the whole log is searched. An earlier
            # wake must never satisfy a new round that stopped before sleep.
            complete = prefix + clean + wake + clean
            for raw, expected in [
                (wake + prefix + clean, "FAIL"),
                (complete + prefix + clean, "FAIL"),
                (complete + complete, "PASS"),
            ]:
                with self.subTest(raw=raw):
                    log.write_text(raw)
                    report = ps.summarize_suite_log(Path(manifest["manifest_path"]), log)
                    self.assertEqual(report["overall"], expected, report)

    def test_per_probe_isolation_raw_fail_regex_and_pass_case(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-suite-sum-") as td:
            out_steps = Path(td) / "inline.steps"
            manifest = ps.compile_suite("hwmon_m1,usb_a1_ro", out_steps)
            self.assertEqual(manifest["probe_count"], 2)
            mpath = Path(manifest["manifest_path"])
            m1 = manifest["probes"][0]["marker"]
            m2 = manifest["probes"][1]["marker"]

            # 1) Genuine PASS case: one-shot early-boot `[usb] pmic-glink state=UP` occurs BEFORE
            #    `[bench] BEGIN m1` (as on real hardware!), while each probe's exec/assert lines
            #    appear strictly inside its own BEGIN..END window.
            good_log = Path(td) / "good.log"
            good_log.write_text(
                "[hwmon] ready: subsys=13\n"
                "[usb] pmic-glink state=UP\n"
                "[s6] online\n"
                f"[bench] BEGIN {m1}\n"
                "[sys] snap: uptime_ms=12345 tsens_max_c=42.0 smmu_err=0\n"
                "[sys] health: fault_mask=0x0 smmu_err=0\n"
                f"[bench] END {m1}\n"
                f"[bench] BEGIN {m2}\n"
                "[usb] qs: 0x0\n"
                "[usb] smmu: SMR[2]=0x80000040\n"
                "[usb] rptr: ok\n"
                "[usb] ssphy: ok\n"
                "[usb] ucsi: sent RO READ_REQ\n"
                "[usb] alt: 0x0\n"
                "[usb] alt:  sent PAN_EN\n"
                "[usb] ucsi: started OPM state machine\n"
                "[usb] dwc3: GSNPSID=0x330a\n"
                "[usb] ucsi-r: valid=1 ver=0x0210\n"
                f"[bench] END {m2}\n",
                encoding="utf-8",
            )
            rep_good = ps.summarize_suite_log(mpath, good_log)
            self.assertEqual(rep_good["overall"], "PASS", rep_good)
            self.assertEqual(rep_good["passed"], 2)
            self.assertTrue(all(p["isolated"] for p in rep_good["probes"]))

            # 2) Raw serial kernel panic (WITHOUT any stderr banner!) MUST fail overall & capture fail regex
            panic_log = Path(td) / "panic.log"
            panic_log.write_text(good_log.read_text(encoding="utf-8") + "panic(cpu 0 caller 0xffff): test\n", encoding="utf-8")
            md_out = Path(td) / "report.md"
            json_out = Path(td) / "report.json"
            rep_panic = ps.summarize_suite_log(mpath, panic_log, out_md=md_out, out_json=json_out)
            self.assertEqual(rep_panic["overall"], "FAIL")
            self.assertTrue(rep_panic["fail_regex_or_session_failed"])
            self.assertTrue(md_out.is_file())
            self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["overall"], "FAIL")

            # 3) Per-probe isolation: if probe 2 never ran (no BEGIN m2), probe 2 MUST FAIL even if probe 1 passed
            partial_log = Path(td) / "partial.log"
            partial_log.write_text(
                "[hwmon] ready: subsys=13\n"
                "[s6] online\n"
                f"[bench] BEGIN {m1}\n"
                "[sys] snap: uptime_ms=12345 tsens_max_c=42.0 smmu_err=0\n"
                "[sys] health: fault_mask=0x0 smmu_err=0\n"
                f"[bench] END {m1}\n",
                encoding="utf-8",
            )
            rep_partial = ps.summarize_suite_log(mpath, partial_log)
            self.assertEqual(rep_partial["overall"], "FAIL")
            self.assertEqual(rep_partial["probes"][0]["status"], "PASS")
            self.assertEqual(rep_partial["probes"][1]["status"], "FAIL")

    def test_ufs_bench_requires_current_random_and_sequential_results(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-suite-ufs-") as td:
            root = Path(td)
            suite = root / "ufs.suite"
            suite.write_text("ufs_qd32\n", encoding="utf-8")
            manifest = ps.compile_suite(str(suite), root / "ufs.steps")
            probe = manifest["probes"][0]
            marker = probe["marker"]
            diag = "[ufs] diag: CAP=0x1f qd=16 irq=1(cnt=7000)"
            good = ("[ufs] bench: 8T-4K-rand 4000 ops in 800 ms -> 5000 IOPS "
                    "(err=0 dirq=1533 peak=8 qd=16 irq=1) | 32MiB-seq=833 MB/s")
            log = root / "serial.log"
            for line, expected in (
                (good, "PASS"),
                (good.replace("dirq=1533", "dirq=0").replace("833 MB", "1 MB"), "PASS"),
                (good.replace("err=0", "err=1"), "FAIL"),
                (good.replace(" irq=1", " irq=0"), "FAIL"),  # dirq=1533 is not irq=1
                (good.replace(" irq=1", " irq=10"), "FAIL"),
                (good.replace("qd=16", "qd=1"), "FAIL"),
                (good.replace("833 MB", "0 MB"), "FAIL"),
                (good.split(" | ")[0], "FAIL"),
                (good.removesuffix(" MB/s"), "FAIL"),
                (good.replace(" | ", "\n"), "FAIL"),
            ):
                with self.subTest(line=line):
                    log.write_text(
                        f"{good}\nagx: started on NativeAdrenoGpuPublished\n"
                        f"[bench] BEGIN {marker}\n{diag}\n{line}\n{diag}\n"
                        "[isa] ID_AA64ISAR0_EL1=0x10\n[sys] snap: uptime_ms=42000 smmu_err=0\n"
                        f"[bench] END {marker}\n", encoding="utf-8")
                    report = ps.summarize_suite_log(Path(manifest["manifest_path"]), log)
                    self.assertFalse(report["fail_regex_or_session_failed"])
                    self.assertEqual(report["overall"], expected)

            # Only exec checks new output. A historical success can satisfy a later assert.
            step = next(s for s in probe["steps"] if s.startswith("exec:ufs bench::"))
            self.assertNotRegex(good.replace("err=0", "err=3"), ps._extract_step_regex(step))

    def test_boot_wait_dedup_matches_escaped_steps_syntax(self) -> None:
        self.assertIsNotNone(ps._COMMON_BOOT_WAIT_RE.match(r"wait:\[hwmon\] ready:.*subsys=13::45"))
        self.assertIsNotNone(ps._COMMON_BOOT_WAIT_RE.match(r"wait:\[s6\]|loginwindow::40"))
        self.assertIsNotNone(ps._COMMON_BOOT_WAIT_RE.match("wait:agx: started on NativeAdrenoGpuPublished::90"))

    def test_missing_probe_rejected(self) -> None:
        with self.assertRaises(FileNotFoundError):
            ps.resolve_suite_spec("hwmon_m1,nonexistent_probe_xyz")

    def test_shell_wrappers_validate_suite_under_current_python(self) -> None:
        import subprocess

        # Exercises dev_cycle.sh inline probe_suite import (catches Python 3.14 sys.modules dataclass bug)
        res = subprocess.run(
            ["bash", str(ROOT / "scripts/dev_cycle.sh"), "--suite", "smoke", "--autoreset", "300", "--dry-run"],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.assertEqual(res.returncode, 0, f"stdout={res.stdout}\nstderr={res.stderr}")
        self.assertIn("Probe suite  : smoke", res.stdout)
        self.assertIn("opd-autoreset=300", res.stdout)
        self.assertIn("--disarm-autoreset", res.stdout)

        # Exercises boot_and_probe.sh early suite validation before checking img path
        res2 = subprocess.run(
            ["bash", str(ROOT / "scripts/boot_and_probe.sh"), "--suite", "smoke", "/nonexistent/img.img", "/tmp/x.log"],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        # Should pass suite validation and fail later on missing image (not Python AttributeError)
        self.assertNotIn("Traceback", res2.stderr)
        self.assertIn("boot image not found", res2.stderr)


if __name__ == "__main__":
    unittest.main()
