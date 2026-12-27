#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/verify_macos_apis.py and tools/tablet/verify_macos_apis.mm."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import verify_macos_apis as vma  # noqa: E402


SAMPLE_SUITE_OK = """\
=== OPD2515 macOS API Verification Suite ===
[PASS] T1_P0-1_VTCopyVideoEncoderList: status=0 count=20 ave.avc=1 ave.hevc=1
[PASS] T2_P0-2_IODeviceTree_arm_io_compatible: len=15 str='arm-io,vmapple'
[PASS] T3_P0-3_VTProperties_esup_eset_ecop: supMissing=0[] rwFails=0 usingHW=1
[PASS] T4a_P0-4_H264_LL_ON_1260x840: encID=h264.rtvc prep=0 enc=15/15(bad=0) dec=15/15(nonBlank=15,bad=0) cfg=1 bytes=458189
[PASS] T5_P1-1_CoreAudio_Mic_Restart_And_Opus: mic=1(48000Hz) cycles=(14400,14400) opusOk=1(193B)
[PASS] T6_P1-2_osver_cap_proc_filter: normal=27.3 | Skydive=[sysctl=27.2 ns=27.3.0] | SkyComputerUseClient=[sysctl=27.2 ns=27.3.0]
[SOAK-PROGRESS] t=15.0s/60s seg=0(H264_LL_1260x840) enc=360(bad=0) dec=360(bad=0) opus=740 rss=64.2MB
[PASS] S1_WebRTC_ScreenShare_Soak: dur=60.0s enc=1440(bad=0) dec=1440(nonBlank=1440,bad=0) fps=24.0
[PASS] S2_Voice_Call_Mic_Opus_Soak: pcmFrames=2880000 opusPkts=2950 opusErr=0 restarts=4 startFails=0 maxGapMs=32.5
[PASS] S3_Codec_Resolution_Alpha_Churn: sessionsCycled=4 createFails=0 alphaBursts=4(8/8)
=== SUMMARY: 9 passed, 0 failed ===
"""

SERIAL_BEFORE = """\
[video] vt: stage=2 opens=11 msgs=308 sent=274 drop=0 | media: open=10 close=10 | host: sess=36 in=5 out=5 drop=0 skip=0 err=0(stg=0 val=0) unk=0(0x0) rep=274
[audio] mic: published=1 periods=0 pushed=16384 popped=0 dropped=1000 flushed=0 avail=16384 nz=16304 peak=85
[sys] snap: uptime_ms=95273 tsens_max_c=58.2 smmu_err=0
"""

SERIAL_AFTER_OK = """\
[video] vt: stage=2 opens=15 msgs=773 sent=839 drop=0 | media: open=28 close=28 | host: sess=55 in=1500 out=1500 drop=0 skip=0 err=0(stg=0 val=0) unk=0(0x0) rep=839
[audio] mic: published=1 periods=3000 pushed=2880000 popped=2880000 dropped=4580928 flushed=64576 avail=16384 nz=2800000 peak=1165
[sys] snap: uptime_ms=155882 tsens_max_c=71.4 smmu_err=0
"""


class VerifyMacosApisTest(unittest.TestCase):
    def test_parse_suite_output_pass_and_fail(self) -> None:
        ok = vma.parse_suite_output(SAMPLE_SUITE_OK)
        self.assertTrue(ok["ok"])
        self.assertEqual(ok["passed"], 9)
        self.assertEqual(ok["failed"], 0)
        self.assertEqual(len(ok["cases"]), 9)
        self.assertEqual(len(ok["soak_progress"]), 1)

        bad_txt = SAMPLE_SUITE_OK.replace(
            "[PASS] S1_WebRTC_ScreenShare_Soak", "[FAIL] S1_WebRTC_ScreenShare_Soak"
        ).replace("9 passed, 0 failed", "8 passed, 1 failed")
        bad = vma.parse_suite_output(bad_txt)
        self.assertFalse(bad["ok"])
        self.assertEqual(bad["passed"], 8)
        self.assertEqual(bad["failed"], 1)

        # Truncated output without SUMMARY must fail closed
        trunc = vma.parse_suite_output("[PASS] T1_P0-1_VTCopyVideoEncoderList: ok\n")
        self.assertFalse(trunc["ok"])

    def test_serial_invariants_pass_and_fail_closed(self) -> None:
        before = vma.parse_serial_snapshot(SERIAL_BEFORE)
        after = vma.parse_serial_snapshot(SERIAL_AFTER_OK)
        cases = [c["name"] for c in vma.parse_suite_output(SAMPLE_SUITE_OK)["cases"]]

        res = vma.evaluate_serial_invariants(before, after, cases)
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["deltas"]["vt"], {"in": 1495, "out": 1495, "err": 0, "drop": 0})
        self.assertEqual(res["deltas"]["media"], {"open": 28, "close": 28})
        self.assertEqual(res["deltas"]["tsens_max_c"], 71.4)
        self.assertEqual(res["deltas"]["mic"]["flushed"], 64576)

        # Fail closed on SMMU error, thermal over-limit, VPU session leak, VtHost error, mic flush stall
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, smmu_err=1), cases)["ok"])
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, tsens_max_c=96.0), cases)["ok"])
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, media={"open": 28, "close": 27}), cases)["ok"])
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, vt=dict(after["vt"], err=1)), cases)["ok"])
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, vt=dict(after["vt"], out=50)), cases)["ok"])
        self.assertFalse(vma.evaluate_serial_invariants(before, dict(after, mic=dict(after["mic"], flushed=0)), cases)["ok"])

    def test_system_health_invariants(self) -> None:
        b = {"pids": {"WindowServer": 120, "coreaudiod": 200, "VTEncoderXPCService": None, "VTDecoderXPCService": 300}, "ips_count": 2}
        a = {"pids": {"WindowServer": 120, "coreaudiod": 200, "VTEncoderXPCService": 901, "VTDecoderXPCService": 300}, "ips_count": 2}
        # Lazy XPC service launch (None -> 901) is normal and must pass
        self.assertTrue(vma.evaluate_system_health(b, a, [])["ok"])
        # Existing daemon PID restart must fail closed
        a_drift = {"pids": dict(a["pids"], coreaudiod=201), "ips_count": 2}
        self.assertFalse(vma.evaluate_system_health(b, a_drift, [])["ok"])
        # New .ips crash report must fail closed
        self.assertFalse(vma.evaluate_system_health(b, dict(a, ips_count=3), [])["ok"])
        # Any VCPRealtimeEncoder/VT error log must fail closed
        self.assertFalse(vma.evaluate_system_health(b, a, ["Failed to update DBP context"])["ok"])

    def test_remote_health_command(self) -> None:
        # Execute the generated remote program. Only the process table and paths are fixtures.
        run = subprocess.run
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "python3").symlink_to(sys.executable)
            pgrep = root / "pgrep"
            pgrep.write_text("""#!/bin/sh
case "$2" in
    WindowServer) echo 120 ;;
    coreaudiod) echo "$CORE_PID" ;;
    VTEncoderXPCService) exit 1 ;;
    VTDecoderXPCService) echo 300 ;;
    *) exit 2 ;;
esac
""")
            pgrep.chmod(0o700)
            env = {"HOME": td, "PATH": td, "CORE_PID": "200"}
            system = root / "system"
            system.mkdir()
            (system / "old.ips").touch()
            (system / "unrelated.txt").touch()

            def local(cmd, **kwargs):
                self.assertEqual(cmd[0], "ssh")
                self.assertEqual(cmd[-1].count("/Library/Logs/DiagnosticReports"), 1)
                script = cmd[-1].replace("/Library/Logs/DiagnosticReports", "system")
                return run(["/bin/sh", "-c", script], cwd=td, env=env, **kwargs)

            with patch.object(vma.subprocess, "run", side_effect=local):
                before = vma._read_remote_health("offline")
                expected = {"WindowServer": 120, "coreaudiod": 200,
                            "VTEncoderXPCService": None, "VTDecoderXPCService": 300}
                self.assertEqual(before, {"pids": expected, "ips_count": 1})
                user = root / "Library/Logs/DiagnosticReports"
                user.mkdir(parents=True)
                (user / "new.ips").touch()
                env["CORE_PID"] = "201"
                after = vma._read_remote_health("offline")
                health = vma.evaluate_system_health(before, after, [])
                self.assertFalse(health["ok"])
                self.assertEqual(health["new_ips"], 1)
                self.assertEqual(health["pid_drift"], {"coreaudiod": [200, 201]})
                pgrep.write_text("#!/bin/sh\nexit 2\n")
                missing = vma._read_remote_health("offline")
                self.assertFalse(vma.evaluate_system_health(missing, missing, [])["ok"])

    def test_unavailable_health_cannot_pass(self) -> None:
        good = {"pids": dict.fromkeys(vma.WATCHED_DAEMONS, 100), "ips_count": 1}
        for rc, payload in [
            (255, json.dumps(good)), (0, ""), (0, "private-text"), (0, "null"),
            (0, json.dumps(dict(good, extra="private"))), (0, json.dumps(dict(good, ips_count="1"))),
            (0, '{"pids":{},"ips_count":0}'), (0, json.dumps({"pids": good["pids"]})),
            (0, json.dumps(dict(good, ips_count=-1))), (0, json.dumps(dict(good, ips_count=True))),
            (0, json.dumps(dict(good, pids=dict(good["pids"], coreaudiod=False)))),
        ]:
            with self.subTest(rc=rc, payload=payload), patch.object(
                vma.subprocess, "run", return_value=subprocess.CompletedProcess([], rc, payload, "private-stderr")
            ):
                bad = vma._read_remote_health("offline")
                self.assertNotIn("private", repr(bad))
                for a, b in ((bad, good), (good, bad), (bad, bad)):
                    result = vma.evaluate_system_health(a, b, [])
                    self.assertFalse(result["ok"])
                    self.assertIsNone(result["new_ips"])
                    self.assertIsNone(result["pid_drift"])
                self.assertEqual(vma.evaluate_system_health(bad, bad, ["VT error"])["vt_log_error_count"], 1)

    def test_incomplete_health_comparison(self) -> None:
        old_fallback = {"pids": {}, "ips_count": 0}
        self.assertFalse(vma.evaluate_system_health(old_fallback, old_fallback, [])["ok"])

    def test_health_timeout_is_reported(self) -> None:
        with patch.object(vma.subprocess, "run", side_effect=subprocess.TimeoutExpired("ssh", 15)):
            missing = vma._read_remote_health("offline")
        self.assertFalse(vma.evaluate_system_health(missing, missing, [])["ok"])

    def test_compile_mm_on_darwin(self) -> None:
        if sys.platform != "darwin":
            return
        with tempfile.TemporaryDirectory() as td:
            out_bin = Path(td) / "verify_macos_apis"
            built = vma.compile_suite(out_bin)
            self.assertTrue(built.is_file())
            self.assertGreater(built.stat().st_size, 16384)


if __name__ == "__main__":
    unittest.main()
