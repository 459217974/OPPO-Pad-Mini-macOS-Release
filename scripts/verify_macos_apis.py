#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-driven on-device macOS API & long-running app-scenario soak runner for OPD2515.

Compiles `tools/tablet/verify_macos_apis.mm` on the Mac host (without holding the
device lease), acquires a `device_lease.py` lock only for the on-device execution
window, runs the 10-case API suite plus optional real-world concurrent application
soak (`--soak-sec N`: WebRTC low-latency screen share + concurrent voice-call Mic/Opus
+ codec/resolution/alpha churn), and verifies system & kernel stability invariants:
  - Kernel serial: `smmu_err == 0`, `VtHost err == 0 / drop == 0 / out >= in`,
    `media open == close` (no VPU session leaks), `audio mic flushed/popped > 0`,
    and `tsens_max_c < 95.0`.
  - macOS system health: 0 new `.ips` crash reports, 0 `daemon_pid_drift` across
    `WindowServer` / `coreaudiod` / `VTEncoderXPCService` / `VTDecoderXPCService`,
    and 0 `VCPRealtimeEncoder` / `VTEncoderXPCService` DPB/-12902/-12703 log errors.

Usage:
  python3 scripts/verify_macos_apis.py                         # fast 10-case API check
  python3 scripts/verify_macos_apis.py --soak-sec 60           # 10-case + 60s concurrent app soak
  python3 scripts/verify_macos_apis.py --soak-sec 300 --soak-only  # 5-min app soak only
  python3 scripts/verify_macos_apis.py --only T4,T5            # filtered API subset
  python3 scripts/verify_macos_apis.py --build-only            # compile & sign on host only

Zero third-party Python dependencies.
"""
from __future__ import annotations

import argparse
import json
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SRC_MM = ROOT / "tools" / "tablet" / "verify_macos_apis.mm"
DEFAULT_OUT_DIR = ROOT / "out" / "verify-macos-apis"
REMOTE_BIN = "/tmp/opd2515_verify_macos_apis"

FRAMEWORKS = (
    "Foundation",
    "VideoToolbox",
    "CoreMedia",
    "CoreVideo",
    "CoreAudio",
    "AVFoundation",
    "CoreGraphics",
    "IOKit",
    "Metal",
)

WATCHED_DAEMONS = (
    "WindowServer",
    "coreaudiod",
    "VTEncoderXPCService",
    "VTDecoderXPCService",
)

RE_CASE = re.compile(r"^\[(PASS|FAIL)\]\s+(\S+):\s*(.*)$")
RE_PROGRESS = re.compile(r"^\[SOAK-PROGRESS\]\s+(.*)$")
RE_SUMMARY = re.compile(r"^=== SUMMARY:\s+(\d+)\s+passed,\s+(\d+)\s+failed\s+===$")
RE_VT_MEDIA = re.compile(r"media:\s*open=(\d+)\s+close=(\d+)")
RE_VT_HOST = re.compile(
    r"host:\s*sess=(\d+)\s+in=(\d+)\s+out=(\d+)\s+drop=(\d+)\s+skip=(\d+)\s+err=(\d+)"
)
RE_AUDIO_MIC = re.compile(
    r"\[audio\]\s+mic:\s+published=(\d+)\s+periods=(\d+)\s+pushed=(\d+)\s+popped=(\d+)\s+"
    r"dropped=(\d+)\s+flushed=(\d+)\s+avail=(\d+)\s+nz=(\d+)\s+peak=(\d+)"
)
RE_SYS_SNAP = re.compile(r"\[sys\]\s+snap:.*?\btsens_max_c=([0-9.]+).*?\bsmmu_err=(\d+)")
RE_SYS_SNAP_SMMU_ONLY = re.compile(r"\[sys\]\s+snap:.*?\bsmmu_err=(\d+)")


def parse_suite_output(text: str) -> dict[str, Any]:
    """Parse stdout from `verify_macos_apis` into structured case and soak progress results."""
    cases: list[dict[str, Any]] = []
    progress: list[str] = []
    summary_passed: int | None = None
    summary_failed: int | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        m = RE_CASE.match(line)
        if m:
            cases.append({
                "status": m.group(1),
                "name": m.group(2),
                "detail": m.group(3),
            })
            continue
        mp = RE_PROGRESS.match(line)
        if mp:
            progress.append(mp.group(1))
            continue
        ms = RE_SUMMARY.match(line)
        if ms:
            summary_passed = int(ms.group(1))
            summary_failed = int(ms.group(2))
    passed = sum(1 for c in cases if c["status"] == "PASS")
    failed = sum(1 for c in cases if c["status"] == "FAIL")
    return {
        "cases": cases,
        "soak_progress": progress,
        "passed": passed,
        "failed": failed,
        "summary_passed": summary_passed,
        "summary_failed": summary_failed,
        "ok": (
            len(cases) > 0
            and failed == 0
            and summary_failed == 0
            and summary_passed == passed
        ),
    }


def parse_serial_snapshot(text: str) -> dict[str, Any]:
    """Extract the latest VtHost, Iris media open/close, audio mic, thermal, and SMMU counters."""
    vt: dict[str, int] | None = None
    media: dict[str, int] | None = None
    mic: dict[str, int] | None = None
    smmu_err: int | None = None
    tsens_max_c: float | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        mm = RE_VT_MEDIA.search(line)
        if mm:
            media = {"open": int(mm.group(1)), "close": int(mm.group(2))}
        mv = RE_VT_HOST.search(line)
        if mv:
            vt = {
                "sess": int(mv.group(1)),
                "in": int(mv.group(2)),
                "out": int(mv.group(3)),
                "drop": int(mv.group(4)),
                "skip": int(mv.group(5)),
                "err": int(mv.group(6)),
            }
        ma = RE_AUDIO_MIC.search(line)
        if ma:
            mic = {
                "published": int(ma.group(1)),
                "periods": int(ma.group(2)),
                "pushed": int(ma.group(3)),
                "popped": int(ma.group(4)),
                "dropped": int(ma.group(5)),
                "flushed": int(ma.group(6)),
                "avail": int(ma.group(7)),
                "nz": int(ma.group(8)),
                "peak": int(ma.group(9)),
            }
        ms = RE_SYS_SNAP.search(line)
        if ms:
            tsens_max_c = float(ms.group(1))
            smmu_err = int(ms.group(2))
        else:
            ms2 = RE_SYS_SNAP_SMMU_ONLY.search(line)
            if ms2:
                smmu_err = int(ms2.group(1))
    return {
        "vt": vt,
        "media": media,
        "mic": mic,
        "smmu_err": smmu_err,
        "tsens_max_c": tsens_max_c,
    }


def evaluate_serial_invariants(
    before: dict[str, Any],
    after: dict[str, Any],
    case_names: list[str],
    max_tsens_c: float = 95.0,
) -> dict[str, Any]:
    """Validate kernel serial invariants across the API/soak run (fail-closed)."""
    failures: list[str] = []
    deltas: dict[str, Any] = {}

    if after.get("smmu_err") is None:
        failures.append("missing post-run sys snap smmu_err")
    elif after["smmu_err"] != 0:
        failures.append(f"smmu_err={after['smmu_err']} (expected 0)")

    tsens = after.get("tsens_max_c")
    if tsens is not None:
        deltas["tsens_max_c"] = tsens
        if tsens >= max_tsens_c:
            failures.append(f"thermal limit exceeded: tsens_max_c={tsens} >= {max_tsens_c}")

    ran_video = any(c.startswith(("T3_", "T4", "S1_", "S3_")) for c in case_names)
    ran_video_frames = any(c.startswith(("T4", "S1_")) for c in case_names)
    vt_b = before.get("vt")
    vt_a = after.get("vt")
    if ran_video:
        if not vt_b or not vt_a:
            failures.append("missing VtHost serial counters")
        else:
            d_in = vt_a["in"] - vt_b["in"]
            d_out = vt_a["out"] - vt_b["out"]
            d_err = vt_a["err"] - vt_b["err"]
            d_drop = vt_a["drop"] - vt_b["drop"]
            deltas["vt"] = {"in": d_in, "out": d_out, "err": d_err, "drop": d_drop}
            if d_err != 0 or vt_a["err"] != 0:
                failures.append(f"VtHost errors non-zero (before={vt_b['err']}, after={vt_a['err']})")
            if d_drop != 0:
                failures.append(f"VtHost dropped {d_drop} frames")
            if ran_video_frames and (d_in <= 0 or d_out < d_in):
                failures.append(f"VtHost frame mismatch: in_delta={d_in}, out_delta={d_out}")
        media_a = after.get("media")
        if media_a:
            deltas["media"] = media_a
            if media_a["open"] != media_a["close"]:
                failures.append(f"Iris VPU session leak: open={media_a['open']} != close={media_a['close']}")

    ran_audio = any(c.startswith(("T5_", "S2_")) for c in case_names)
    mic_b = before.get("mic")
    mic_a = after.get("mic")
    if ran_audio:
        if not mic_b or not mic_a:
            failures.append("missing audio mic serial counters")
        else:
            d_flushed = mic_a["flushed"] - mic_b["flushed"]
            d_popped = mic_a["popped"] - mic_b["popped"]
            deltas["mic"] = {
                "flushed": d_flushed,
                "popped": d_popped,
                "peak": mic_a["peak"],
                "nz": mic_a["nz"],
            }
            if d_flushed <= 0:
                failures.append(f"audio mic startIO flush did not advance (flushed_delta={d_flushed})")
            if d_popped <= 0:
                failures.append(f"audio mic popped_delta={d_popped} (expected > 0)")
            if mic_a["nz"] <= 0 or mic_a["peak"] <= 0:
                failures.append(f"audio mic non-zero/peak invalid (nz={mic_a['nz']}, peak={mic_a['peak']})")

    return {"ok": len(failures) == 0, "failures": failures, "deltas": deltas}


def _valid_health_snapshot(data: Any) -> bool:
    if not isinstance(data, dict) or set(data) != {"pids", "ips_count"}:
        return False
    pids, count = data["pids"], data["ips_count"]
    return (
        type(count) is int and count >= 0
        and isinstance(pids, dict) and set(pids) == set(WATCHED_DAEMONS)
        and all(pid is None or (type(pid) is int and pid > 0) for pid in pids.values())
    )


def evaluate_system_health(
    before: dict[str, Any],
    after: dict[str, Any],
    vt_log_errors: list[str],
) -> dict[str, Any]:
    """Verify zero daemon PID drift, zero new .ips crashes, and zero VT/DPB log errors."""
    failures: list[str] = []
    pid_drift: dict[str, list[int | None]] | None = None
    new_ips = None
    for phase, snapshot in (("pre", before), ("post", after)):
        if not _valid_health_snapshot(snapshot):
            reason = snapshot.get("error", "invalid health snapshot")
            failures.append(f"{phase}-run health unavailable: {reason}")

    if not failures:
        pid_drift = {}
        for name in WATCHED_DAEMONS:
            pb = before["pids"][name]
            pa = after["pids"][name]
            if pb is not None and pa != pb:
                pid_drift[name] = [pb, pa]
        if pid_drift:
            failures.append(f"daemon PID drift: {pid_drift}")

        new_ips = max(0, after["ips_count"] - before["ips_count"])
        if new_ips > 0:
            failures.append(f"new crash reports (.ips): {new_ips}")

    if vt_log_errors:
        failures.append(f"VCPRealtimeEncoder/VT log errors ({len(vt_log_errors)}): {vt_log_errors[0]}")

    return {
        "ok": len(failures) == 0,
        "pid_drift": pid_drift,
        "new_ips": new_ips,
        "vt_log_error_count": len(vt_log_errors),
        "vt_log_errors": vt_log_errors[:10],
        "failures": failures,
    }


def compile_suite(out_bin: Path, src: Path = SRC_MM) -> Path:
    """Compile and ad-hoc sign the arm64 Objective-C++ test binary on the Mac host."""
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-arch", "arm64", "-fobjc-arc"]
    for fw in FRAMEWORKS:
        cmd.extend(["-framework", fw])
    cmd.extend([str(src), "-o", str(out_bin)])
    subprocess.run(cmd, check=True)
    subprocess.run(["codesign", "-f", "-s", "-", str(out_bin)], check=True, stdout=subprocess.DEVNULL)
    return out_bin


def _ssh_opts() -> list[str]:
    return [
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "ConnectTimeout=5",
        "-o", "LogLevel=ERROR",
    ]


def _resolve_ssh_target(host_override: str | None) -> str:
    if host_override:
        return host_override if "@" in host_override else f"macos@{host_override}"
    sys.path.insert(0, str(ROOT / "scripts"))
    import ui_harness  # noqa: E402

    _iface, ip = ui_harness.discover_en1_ssh_target(wait_sec=5.0)
    return f"macos@{ip}"


def _read_serial_snapshot() -> dict[str, Any]:
    cmd = [
        sys.executable,
        str(ROOT / "scripts" / "usb_console.py"),
        "--no-lease",
        "--step", r"exec:video status::\[video\] vt:.*::6",
        "--step", r"exec:audio::\[audio\] dp:.*::6",
        "--step", r"exec:sys snap::\[sys\] snap:.*::6",
        "--seconds", "0.5",
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    return parse_serial_snapshot(res.stdout + "\n" + res.stderr)


def _read_remote_health(target: str) -> dict[str, Any]:
    # Keep compound statements on their own lines in the remote Python program.
    program = """\
import json, pathlib, subprocess, sys

pids = {}
for name in sys.argv[1:]:
    result = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True)
    if result.returncode == 1 and not result.stdout.strip():
        pids[name] = None
    else:
        result.check_returncode()
        pids[name] = int(result.stdout.splitlines()[0])

ips = 0
for directory in (pathlib.Path("/Library/Logs/DiagnosticReports"), pathlib.Path.home() / "Library/Logs/DiagnosticReports"):
    try:
        ips += sum(1 for entry in directory.iterdir() if entry.name.endswith(".ips"))
    except FileNotFoundError:
        pass
print(json.dumps({"pids": pids, "ips_count": ips}))
"""
    script = shlex.join(["python3", "-c", program, *WATCHED_DAEMONS])
    try:
        res = subprocess.run(["ssh", *_ssh_opts(), target, script], capture_output=True, text=True, timeout=15)
        if res.returncode:
            return {"error": f"health command exited {res.returncode}"}
        data = json.loads(res.stdout)
    except subprocess.TimeoutExpired:
        return {"error": "health command timed out"}
    except (OSError, ValueError):
        return {"error": "cannot read health snapshot"}

    if _valid_health_snapshot(data):
        return data
    return {"error": "invalid health snapshot"}


def _scan_vt_log_errors(target: str, window_sec: int) -> list[str]:
    win = max(15, int(window_sec) + 15)
    cmd = (
        f"log show --last {win}s --style compact --predicate "
        "\"(subsystem == 'com.apple.VideoProcessing' OR process == 'VTEncoderXPCService') "
        "AND (eventMessage CONTAINS 'Failed to update DBP' OR eventMessage CONTAINS 'FinishCompress() is failed' "
        "OR eventMessage CONTAINS '-12902' OR eventMessage CONTAINS '-12703')\" 2>/dev/null | "
        "grep -v '^Timestamp' | tail -n 20 || true"
    )
    res = subprocess.run(["ssh", *_ssh_opts(), target, cmd], capture_output=True, text=True, timeout=30)
    return [line.strip() for line in res.stdout.splitlines() if line.strip()]


def _run_on_device(args: argparse.Namespace, bin_path: Path, out_dir: Path) -> int:
    target = _resolve_ssh_target(args.host)
    before_serial = _read_serial_snapshot() if not args.no_serial else {}
    before_health = _read_remote_health(target)

    with bin_path.open("rb") as fh:
        subprocess.run(
            ["ssh", *_ssh_opts(), target, f"cat > {REMOTE_BIN} && chmod +x {REMOTE_BIN}"],
            stdin=fh,
            check=True,
            timeout=30,
        )

    remote_args = [REMOTE_BIN]
    if args.only:
        remote_args.extend(["--only", args.only])
    if args.expected_osver:
        remote_args.extend(["--expected-osver", args.expected_osver])
    if args.expected_cap:
        remote_args.extend(["--expected-cap", args.expected_cap])
    if args.soak_sec > 0:
        remote_args.extend(["--soak-sec", str(args.soak_sec), "--soak-fps", str(args.soak_fps)])
    if args.soak_only:
        remote_args.append("--soak-only")
    remote_cmd = " ".join(remote_args) + f"; rc=$?; rm -f {REMOTE_BIN}; exit $rc"

    t0 = time.monotonic()
    run_res = subprocess.run(
        ["ssh", *_ssh_opts(), target, remote_cmd],
        capture_output=True,
        text=True,
        timeout=max(120, args.soak_sec + 180),
    )
    elapsed_s = round(time.monotonic() - t0, 2)
    after_serial = _read_serial_snapshot() if not args.no_serial else {}
    after_health = _read_remote_health(target)
    vt_log_errors = _scan_vt_log_errors(target, int(elapsed_s))

    suite = parse_suite_output(run_res.stdout)
    case_names = [c["name"] for c in suite["cases"]]
    serial_check = (
        evaluate_serial_invariants(before_serial, after_serial, case_names)
        if not args.no_serial
        else {"ok": True, "failures": [], "deltas": {}}
    )
    health_check = evaluate_system_health(before_health, after_health, vt_log_errors)

    overall_ok = (run_res.returncode == 0) and suite["ok"] and serial_check["ok"] and health_check["ok"]
    report = {
        "ok": overall_ok,
        "target": target,
        "soak_sec": args.soak_sec,
        "soak_fps": args.soak_fps,
        "elapsed_s": elapsed_s,
        "exit_code": run_res.returncode,
        "suite": suite,
        "serial_before": before_serial,
        "serial_after": after_serial,
        "serial_check": serial_check,
        "health_before": before_health,
        "health_after": after_health,
        "health_check": health_check,
    }
    report_path = out_dir / f"{args.tag}-report.json"
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")

    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    else:
        print(run_res.stdout.rstrip())
        if not args.no_serial:
            print(
                f"Serial invariants: {'PASS' if serial_check['ok'] else 'FAIL'} "
                f"deltas={json.dumps(serial_check['deltas'])} smmu_err={after_serial.get('smmu_err')}"
            )
            for fail in serial_check["failures"]:
                print(f"  SERIAL FAIL: {fail}", file=sys.stderr)
        print(
            f"System health: {'PASS' if health_check['ok'] else 'FAIL'} "
            f"pid_drift={health_check['pid_drift']} new_ips={health_check['new_ips']} "
            f"vt_log_errs={health_check['vt_log_error_count']}"
        )
        for fail in health_check["failures"]:
            print(f"  HEALTH FAIL: {fail}", file=sys.stderr)
        print(f"Report: {report_path}")
    return 0 if overall_ok else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Compile & run OPD2515 on-device macOS API & app-soak verification suite.")
    ap.add_argument("--only", help="Comma-separated case substring filters (e.g. T4,T5)")
    ap.add_argument("--soak-sec", type=int, default=0, help="Seconds to run concurrent WebRTC+Mic+Opus+Churn soak (e.g. 60, 300, 1800)")
    ap.add_argument("--soak-fps", type=int, default=24, help="Target FPS during video soak (default: 24)")
    ap.add_argument("--soak-only", action="store_true", help="Skip T1-T7 smoke cases and run only S1-S3 soak")
    ap.add_argument("--expected-osver", default="27.3", help="Expected uncapped kern.osproductversion")
    ap.add_argument("--expected-cap", default="27.2", help="Expected osver-cap version for Skydive/SkyComputerUseClient")
    ap.add_argument("--host", help="SSH host override (default: auto-discover USB-C ECM en1)")
    ap.add_argument("--tag", default="latest", help="Output report tag under out/verify-macos-apis/")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="Output directory for binary and JSON report")
    ap.add_argument("--build-only", action="store_true", help="Compile & sign test binary on Mac host only")
    ap.add_argument("--no-serial", action="store_true", help="Skip USB-C serial counter cross-check")
    ap.add_argument("--no-lease", action="store_true", help="Skip device_lease.py acquisition (when caller holds lease)")
    ap.add_argument("--lease-wait", type=float, default=180.0, help="Seconds to wait for device_lease")
    ap.add_argument("--json", action="store_true", help="Print JSON report to stdout")
    args = ap.parse_args(argv)

    bin_path = compile_suite(args.out_dir / "verify_macos_apis")
    if args.build_only:
        if args.json:
            print(json.dumps({"ok": True, "binary": str(bin_path)}))
        else:
            print(f"OK: built {bin_path}")
        return 0

    if args.no_lease:
        return _run_on_device(args, bin_path, args.out_dir)

    lease_mode = "shared-ro" if args.no_serial else "exclusive-ui"
    lease_ttl = max(180, args.soak_sec + 180)
    cmd = [
        sys.executable,
        str(ROOT / "scripts" / "device_lease.py"),
        "run",
        "--mode", lease_mode,
        "--owner", f"verify-macos-apis:{args.tag}",
        "--wait", str(args.lease_wait),
        "--ttl", str(lease_ttl),
        "--",
        sys.executable,
        str(Path(__file__).resolve()),
        "--no-lease",
        "--tag", args.tag,
        "--out-dir", str(args.out_dir),
        "--expected-osver", args.expected_osver,
        "--expected-cap", args.expected_cap,
        "--soak-sec", str(args.soak_sec),
        "--soak-fps", str(args.soak_fps),
    ]
    if args.only:
        cmd.extend(["--only", args.only])
    if args.soak_only:
        cmd.append("--soak-only")
    if args.host:
        cmd.extend(["--host", args.host])
    if args.no_serial:
        cmd.append("--no-serial")
    if args.json:
        cmd.append("--json")
    return subprocess.run(cmd).returncode


if __name__ == "__main__":
    raise SystemExit(main())
