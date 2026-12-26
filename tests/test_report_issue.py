#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only Gate C regression tests for `scripts/report_issue.py` and `collect_logs.py` extensions."""
from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
import urllib.parse
import zipfile
from pathlib import Path
from unittest.mock import patch

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))

import collect_logs  # noqa: E402
import report_issue  # noqa: E402


def _make_bundle(
    dest: Path,
    files: dict[str, str],
    extra_binary: dict[str, bytes] | None = None,
) -> Path:
    folder = "opd2515-diag-20261221-120000"
    with zipfile.ZipFile(dest, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for rel, content in files.items():
            zf.writestr(f"{folder}/{rel}", content.encode("utf-8"))
        for rel, raw in (extra_binary or {}).items():
            zf.writestr(f"{folder}/{rel}", raw)
    return dest


class ReportIssueTests(unittest.TestCase):
    def test_bundle_read_inflates_only_bounded_prefix_and_keeps_member_list(self) -> None:
        cap = 2 * 1024 * 1024
        with tempfile.TemporaryDirectory() as td:
            bundle = _make_bundle(Path(td) / "big.zip", {
                "SUMMARY.md": "# example summary\n",
                "manifest.json": '{"schema":"opd2515-diag-v2"}',
                "klog-current.log": "a" * cap + "DO_NOT_READ_THIS_TAIL" * 4096,
            }, {"sample.bin": b"not a real proprietary file"})
            original = zipfile.ZipExtFile.read
            read_sizes = []

            def record_read(member, size=-1):
                read_sizes.append((member.name, size))
                return original(member, size)

            with patch.object(zipfile.ZipExtFile, "read", record_read):
                files, members, manifest = report_issue.load_bundle_zip(bundle)

            self.assertEqual(files["klog-current.log"], "a" * cap)
            self.assertEqual(files["SUMMARY.md"], "# example summary\n")
            self.assertEqual(manifest, {"schema": "opd2515-diag-v2"})
            self.assertNotIn("sample.bin", files)
            self.assertTrue(any(name.endswith("/sample.bin") for name in members))
            self.assertFalse(any(name.endswith("/sample.bin") for name, _ in read_sizes))
            self.assertTrue(read_sizes)
            self.assertTrue(all(0 < size <= cap for _, size in read_sizes), read_sizes)

    def test_klog_delta_by_head_and_wraparound_anchor(self) -> None:
        before = "line1\nline2\nline3\n"
        after = "line1\nline2\nline3\nline4\nline5\n"
        self.assertEqual(
            collect_logs.compute_klog_delta(before, after, before_head=18, after_head=30),
            "line4\nline5\n",
        )
        self.assertEqual(
            collect_logs.compute_klog_delta(before, before, before_head=18, after_head=18),
            "",
        )
        # Ring wraparound without klog_head
        b_wrap = "old0\nline1\nline2\nline3\n"
        a_wrap = "line1\nline2\nline3\nnewA\nnewB\n"
        self.assertEqual(
            collect_logs.compute_klog_delta(b_wrap, a_wrap, None, None),
            "newA\nnewB\n",
        )

    def test_klog_delta_uses_observed_text_not_raw_cursors(self) -> None:
        # The kernel counts CRLF as two bytes. subprocess text mode receives one LF.
        raw = "ssid='PrivateMarker'\r\n"
        added = "[wifi] status\r\n" * 24
        before = raw.replace("\r\n", "\n")
        new = added.replace("\r\n", "\n")
        for head in (len(raw), len(raw + added), None):
            with self.subTest(head=head):
                self.assertEqual(collect_logs.compute_klog_delta(
                    before, before + new, len(raw), head), new)
        # A wrapped ring may begin inside a line. Only a verified overlap
        # identifies the new tail, not an unrelated copy of the last message.
        self.assertEqual(collect_logs.compute_klog_delta(
            "old\nkept\nlast\n", "pt\nlast\nnew\n", 100, 105), "new\n")
        self.assertIsNone(collect_logs.compute_klog_delta(
            "old\nlast\n", "unrelated\nlast\nnew\n", 100, 120))
        self.assertIsNone(collect_logs.compute_klog_delta("old\n", "new\n", 100, 110))
        self.assertIsNone(collect_logs.compute_klog_delta("old\n", "old\n", 100, 104))
        self.assertIsNone(collect_logs.compute_klog_delta(
            "old\nlast\n", "last\nnew\nlast\n", 100, 110))
        self.assertIsNone(collect_logs.compute_klog_delta("old\n", "old\nnew\n", 100, 12))

    def test_klog_delta_does_not_export_a_split_record(self) -> None:
        # The ring can advance between the size snapshot and the first copy.
        # Even an atomic Wi-Fi write can then straddle the end of a sample.
        partial = "[wifi-net] link UP posted to en0 + airportd (connId=7 ssid='Begin LeftHalf"
        record = partial + "RightHalf' freq=5180)\n"
        for start, end in (
            ("old\n" + partial, "old\n" + record),
            ("old\nkept\n" + partial, "kept\n" + record + "next\n"),
            ("old\n", "old\n" + partial),
        ):
            with self.subTest(start=start, end=end):
                self.assertIsNone(collect_logs.compute_klog_delta(start, end))
        delta = collect_logs.compute_klog_delta("old\n", "old\n" + record + "next\n")
        self.assertEqual(delta, record + "next\n")
        self.assertEqual(collect_logs.sanitize_text(delta),
                         "[wifi-net] link UP posted to en0 + airportd (connId=7 ssid=<REDACTED> freq=5180)\nnext\n")

    @unittest.skipUnless(Path("/bin/sh").is_file(), "collector uses POSIX shell on the tablet")
    def test_doctor_unhealthy_is_not_missing_and_repro_reads_health(self) -> None:
        # Issue #140, tools/tablet/opd-hw-check.c: runDoctor returns 1 for UNHEALTHY.
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            tool = home / "bin/opd-hw-check"
            tool.parent.mkdir()
            tool.write_text(
                "#!/bin/sh\n"
                "if [ \"$1\" = --json ]; then echo \"$SNAPSHOT\"; exit \"$STATUS\"; fi\n"
                "echo '  [FAIL] SMMU error ledger == 1'\n"
                "echo '         CB8 FSR=0x80000402'\n"
                "echo 'Result: UNHEALTHY'\nexit 1\n", encoding="utf-8")
            tool.chmod(0o700)
            env = {"HOME": td, "PATH": td, "STATUS": "0", "SNAPSHOT": '{"health":{"smmuErrCount":1}}'}

            def run(cmd, timeout):
                script = cmd[-1]
                if "=== opd-hw-check --doctor ===" not in script and "@@EPOCH=" not in script:
                    return 0, "", ""
                # Isolate the real shell payload from host utilities, files and SSH.
                stubs = (
                    'sysctl(){ case "$2" in kern.opd2515.wifi_diag) echo st=6 ;; '
                    'kern.opd2515.smmu_err) [ -n "$LEGACY" ] && echo "$LEGACY" ;; '
                    '*) echo partial; return 1 ;; esac; }; '
                    'date(){ echo 1; }; head(){ while read -r line; do echo "$line"; done; }; shasum(){ :; }; '
                    'ls(){ echo Retired; echo helper.txt; echo Old.ips; return "${LIST_RC:-0}"; }; '
                    'sort(){ while read -r line; do echo "$line"; done; }; '
                )
                script = script.replace("/usr/local/bin", "$HOME/empty")
                script = script.replace(" /Library/Logs/", ' "$HOME"/system/Library/Logs/')
                p = subprocess.run(["/bin/sh", "-c", stubs + script], env=env, text=True,
                                   capture_output=True, timeout=timeout)
                return p.returncode, p.stdout, p.stderr

            with patch.object(collect_logs, "run_cmd", side_effect=run), patch.object(Path, "home", return_value=home):
                collect_logs.collect_local(home)
                collect_logs.collect_ssh("fixture", home)
                for name in ("local-diag.txt", "ssh-diag.txt"):
                    with self.subTest(name=name):
                        diag = (home / name).read_text(encoding="utf-8")
                        self.assertIn("CB8 FSR=0x80000402", diag)
                        self.assertNotIn("not installed", diag)
                        self.assertIn("smmu_err=1", collect_logs.build_summary("stamp", "local", {}, home, ""))
                for legacy, status, payload, want in (
                    ("", "0", '{"health":{"smmuErrCount":1}}', 1),
                    ("0", "0", '{"health":{"smmuErrCount":1}}', 0),
                    ("", "2", '{"health":{"smmuErrCount":1}}', None),
                    ("", "0", '{"health":{"smmuErrCount":true}}', None),
                    ("", "0", '{"health":{"smmuErrCount":-1}}', None),
                    ("", "0", '{"health":null}', None),
                    ("", "0", '{"health":', None),
                ):
                    env.update(LEGACY=legacy, STATUS=status, SNAPSHOT=payload)
                    with self.subTest(legacy=legacy, status=status, payload=payload):
                        self.assertEqual(collect_logs._capture_repro_state(["fixture"])["smmu_err"], want)
                env["SNAPSHOT"] = "@@WIFI_BEGIN@@\nprivate\n@@WIFI_END@@"
                state = collect_logs._capture_repro_state(None)
                self.assertEqual(state["wifi_diag"], "st=6")
                self.assertIsNone(state["usb_status"])
                env["SNAPSHOT"] = '{"health":{"smmuErrCount":1}}'
                (home / "Library/Logs/DiagnosticReports").mkdir(parents=True)
                env["STATUS"] = "2"
                self.assertEqual(collect_logs._capture_repro_state(None)["reports"], {"Old.ips"})
                env["LIST_RC"] = "1"
                self.assertIsNone(collect_logs._capture_repro_state(None)["reports"])
                env["LIST_RC"] = "0"
                tool.unlink()
                self.assertEqual(collect_logs._capture_repro_state(None)["reports"], {"Old.ips"})
                collect_logs.collect_local(home)
                self.assertIn("not installed", (home / "local-diag.txt").read_text(encoding="utf-8"))
                self.assertIsNone(collect_logs._capture_repro_state(None)["smmu_err"])

    def test_repro_filenames_cannot_replace_a_sample(self) -> None:
        output = '@@REPORTS_BEGIN@@\n@@SMMU=4\n@@REPORTS_END@@\n@@HEALTH_BEGIN@@\n{"health":{"smmuErrCount":1}}\n'
        with patch.object(collect_logs, "run_cmd", return_value=(0, output, "")):
            self.assertEqual(collect_logs._capture_repro_state(None)["smmu_err"], 1)

    def test_interrupted_repro_snapshot_is_unknown(self) -> None:
        for rc in (124, 255):
            with self.subTest(rc=rc), patch.object(collect_logs, "run_cmd", return_value=(rc, "@@REPORTS_END@@\n@@HEALTH_BEGIN@@\n@@SMMU=1\n", "")):
                self.assertIsNone(collect_logs._capture_repro_state(["fixture"])["smmu_err"])

    def test_repro_deltas_require_two_successful_reads_per_source(self) -> None:
        old = "Historical.ips\n"
        log = "before\n"

        def marker(i, names):
            return (f"@@ISO=2026-01-02 03:04:0{i}\n@@EPOCH={100+i}\n@@KLOG_HEAD={7+4*i}\n"
                    "@@WIFI_BEGIN@@\nst=6\n@@WIFI_END@@\n@@USB_BEGIN@@\nusb\n@@USB_END@@\n"
                    f"@@REPORTS_BEGIN@@\n{names}@@REPORTS_END@@\n@@HEALTH_BEGIN@@\n@@SMMU=0\n")

        bad_log = ("log0", "log1", "silent0", "silent1", "wrapped", "split0", "split1")
        for case in ("timeout", "disconnect", "partial", "list", *bad_log, "empty", "valid"):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as td:
                stage = Path(td)
                start = marker(0, "" if case == "empty" else old)
                add_report = case == "valid" or case in bad_log
                end = marker(1, old + ("New.spin\n" if add_report else ""))
                # Apple sysctl -n appends one LF to a successful string read,
                # including an empty ring. A failed show_var can return 0 with no output.
                reads = [(0, start, ""), (0, log + "\n", ""), (0, end, ""), (0, log + "new\n\n", "")]
                if case == "timeout":
                    reads[:2] = [(124, "", "timeout"), (255, "", "unreachable")]
                elif case == "disconnect":
                    reads[2:] = [(255, "", "unreachable"), (124, "partial", "timeout")]
                elif case == "partial":
                    reads[0] = (124, marker(0, ""), "timeout")
                elif case == "list":
                    reads[0] = (0, start.replace("@@REPORTS_END@@", ""), "")
                elif case == "log0":
                    reads[1] = (255, "", "unreachable")
                elif case == "log1":
                    reads[3] = (124, "partial", "timeout")
                elif case == "silent0":
                    reads[1] = (0, "", "")
                elif case == "silent1":
                    reads[3] = (0, "", "")
                elif case == "wrapped":
                    reads[3] = (0, "unrelated\n\n", "")
                elif case in ("split0", "split1"):
                    partial = log + "ssid='Begin LeftHalf"
                    if case == "split0":
                        reads[1] = (0, partial + "\n", "")
                        reads[3] = (0, partial + "RightHalf'\n\n", "")
                    else:
                        reads[3] = (0, partial + "\n", "")
                elif case == "empty":
                    reads[0] = (0, start.replace("HEAD=7", "HEAD=0"), "")
                    reads[1] = (0, "\n", "")
                    reads[3] = (0, "new\n\n", "")
                with patch.object(collect_logs, "run_cmd", side_effect=reads + [(0, "", "")] * 2), \
                     contextlib.redirect_stdout(io.StringIO()):
                    meta = collect_logs._collect_repro_window(stage, ["fixture"], str, 0.001, "")
                diff = (stage / "repro-diff.txt").read_text()
                codes = {f["code"] for f in report_issue.run_local_triage({}, {"meta": meta})}
                if case in ("timeout", "disconnect", "partial", "list"):
                    self.assertNotIn("repro_new_reports_count", meta)
                    self.assertNotIn("repro_new_crashes", codes)
                    self.assertNotIn("Historical.ips", diff)
                    self.assertIn("New DiagnosticReports: unavailable", diff)
                else:
                    self.assertEqual(meta["repro_new_reports_count"], "1")
                    self.assertIn("repro_new_crashes", codes)
                delta = stage / "klog-delta.log"
                if case in ("timeout", "disconnect") or case in bad_log:
                    self.assertFalse(delta.exists())
                    self.assertNotIn("repro_klog_delta_bytes", meta)
                else:
                    self.assertEqual(delta.read_text(), "new\n")
                if case in ("timeout", "disconnect", "partial"):
                    self.assertNotIn("repro_duration_sec", meta)
                    self.assertNotIn("wifi_diag changed", diff)
                self.assertEqual("repro_incomplete" in codes, case not in ("valid", "empty"))

    def test_serial_and_repro_keep_peak_without_inferring_panic(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            stage = Path(td)
            (stage / "serial-console.log").write_text(
                "[sys] health: smmu_err=0\r\n[sys] snap: smmu_err=1\r\n[sys] health: smmu_err=0\r\n")
            self.assertIn("smmu_err=1", collect_logs.build_summary("stamp", "serial", {}, stage, ""))
            (stage / "repro-diff.txt").write_text("T0: t (smmu_err=2)\nT1: t (smmu_err=0)\n")
            self.assertIn("smmu_err=2", collect_logs.build_summary("stamp", "ssh+serial", {}, stage, ""))
            files = {p.name: p.read_text() for p in stage.iterdir()}
            warnings = report_issue.run_local_triage(files, {})
            self.assertEqual([f["code"] for f in warnings], ["smmu_fault"])
            self.assertIn("smmu_err=2", warnings[0]["summary"])
            files["serial-console.log"] += "NO_PANIC PANIC_COUNT=0\n"
            self.assertEqual(report_issue.infer_topic("auto", files, "Wi-Fi", ""), "wifi")
            files["serial-console.log"] += "PANIC\n"
            self.assertEqual(report_issue.infer_topic("auto", files, "", ""), "crash")
            self.assertEqual(report_issue.infer_topic("wifi", files, "", ""), "wifi")

    def test_imported_doctor_and_swift_summary_report_warning_without_crash(self) -> None:
        doctor = "=== opd-hw-check --doctor ===\n  [FAIL] SMMU error ledger == 1\n         CB8 FSR=0x80000402\n"
        for name, value in (
            ("ssh-diag.txt", doctor + "(opd-hw-check not installed)\n"),
            ("local-diag.txt", doctor),
            ("SUMMARY.md", "- **健康标记**: `SMMU_ERR=1` (CB8=0x80000402)"),
            ("repro-diff.txt", "T0: t (smmu_err=0)\nT1: t (smmu_err=1, fault_mask=0x200)"),
        ):
            with self.subTest(name=name):
                files = {name: value}
                findings = report_issue.run_local_triage(files, {})
                self.assertEqual([f["code"] for f in findings].count("smmu_fault"), 1)
                self.assertNotIn("kernel_panic", [f["code"] for f in findings])
                self.assertEqual(report_issue.infer_topic("auto", files, "Wi-Fi", ""), "wifi")

    def test_smmu_unknown_and_unrelated_text_are_not_evidence(self) -> None:
        for invalid in ("None", "-1", "0", "1x", "1.5", "4294967296", "9" * 5000):
            with self.subTest(prefix=invalid[:12]):
                files = {
                    "SUMMARY.md": f"- **健康标记**: `smmu_err={invalid}`\n- **用户备注**: smmu_err=3",
                    "serial-console.log": f"[sys] snap: smmu_err={invalid}",
                    "ssh-diag.txt": "=== opd-hw-check --doctor ===\n  [PASS] SMMU error ledger == 0\n"
                                    "=== wifi_diag ===\n  [FAIL] SMMU error ledger == 3\n",
                }
                self.assertNotIn("smmu_fault", [f["code"] for f in report_issue.run_local_triage(files, {})])
                self.assertEqual(report_issue.infer_topic("auto", files, "", ""), "other")
                self.assertEqual(report_issue.infer_topic("auto", {"SUMMARY.md": "smmu_err=None"}, "", ""), "other")

    def test_token_and_private_key_sanitization(self) -> None:
        raw = (
            "Authorization: Bearer abcdef1234567890XYZ\n"
            "token=ghp_1234567890abcdefghijklmnopQRST\n"
            "github_pat_11ABCDEFGH_0123456789abcdefghijk\n"
            "key=sk-proj-1234567890abcdefghijklmnop\n"
            "-----BEGIN OPENSSH PRIVATE KEY-----\nSECRET\n-----END OPENSSH PRIVATE KEY-----\n"
        )
        clean = collect_logs.sanitize_text(raw)
        for leaked in ("ghp_123456", "github_pat_11", "sk-proj-123", "abcdef1234567890", "BEGIN OPENSSH"):
            self.assertNotIn(leaked, clean)
        self.assertEqual(report_issue.audit_privacy_leaks(clean), [])

    def test_privacy_audit_blocks_raw_secrets_and_proprietary_binaries(self) -> None:
        bad_text = (
            "Found ghp_1234567890abcdefghijklmnopQRST at 192.168.1.99 "
            "mac=aa:bb:cc:dd:ee:ff user=/Users/alice/work email=alice@example.com"
        )
        violations = report_issue.audit_privacy_leaks(
            bad_text,
            bundle_members=["opd2515-diag-x/SUMMARY.md", "opd2515-diag-x/vpu40_1v.mbn"],
        )
        rules = {v["rule"] for v in violations}
        self.assertIn("github_token", rules)
        self.assertIn("ipv4_address", rules)
        self.assertIn("mac_address", rules)
        self.assertIn("email", rules)
        self.assertIn("macos_user_path", rules)
        self.assertIn("proprietary_binary", rules)

    def test_privacy_audit_allows_version_strings_and_redacted_placeholders(self) -> None:
        ok_text = (
            "OPD2515_16.0.8.310(CN01) · Version 26.3.1.0 · release=v0.5.0\n"
            "path=/Users/<user>/Desktop path2=/Users/Shared/x path3=/Users/macos/Library\n"
            "ip=<LAN_IP> v6=<LINK_LOCAL_V6%en18> mac=<MAC> email=<EMAIL> loopback=127.0.0.1\n"
        )
        self.assertEqual(report_issue.audit_privacy_leaks(ok_text), [])

    def test_triage_detects_abl_fastboot_and_suppresses_new_issue(self) -> None:
        files = {
            "SUMMARY.md": "# OPD2515 诊断摘要",
            "fastboot-getvar.txt": "product: taro\n",
        }
        triage = report_issue.run_local_triage(files, {"meta": {"fastboot_product": "taro"}})
        codes = {f["code"] for f in triage}
        self.assertIn("abl_fastboot", codes)
        self.assertTrue(any(f["suppress_new_issue"] for f in triage))

    def test_triage_detects_build_pins_mismatch_and_dirty_build(self) -> None:
        files = {
            "SUMMARY.md": "# OPD2515 诊断摘要",
            "build-env.txt": (
                "=== Firmware .pins Verification ===\n"
                "  MISMATCH gen80900_zap.mbn (actual=100B sha=aaaa expected=200B sha=bbbb)\n"
            ),
            "build-log-tail.txt": "FAIL: Gate B sha256 mismatch on gen80900_zap.mbn\n",
        }
        manifest = {"mode": "build-env", "meta": {"repo_head": "64cf077", "repo_dirty": "true"}}
        triage = report_issue.run_local_triage(files, manifest)
        codes = {f["code"] for f in triage}
        self.assertIn("pins_mismatch", codes)
        self.assertIn("dirty_build", codes)
        topic = report_issue.infer_topic("auto", files, "", "")
        self.assertEqual(topic, "build")
        stage = report_issue.infer_stage("", topic, files, triage)
        self.assertEqual(stage, "A")

    def test_end_to_end_bundle_to_draft_respects_budget_and_web_url_cap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            big_klog = "".join(f"[t={i}] native-metal: rejected format BGRA10XR\n" for i in range(1500))
            bundle = _make_bundle(
                tdp / "opd2515-diag-test.zip",
                {
                    "SUMMARY.md": "# OPD2515 诊断摘要 (20261221-120000)\n- **构建指纹**: `release=v0.5.0 git=64cf0770`\n",
                    "manifest.json": json.dumps(
                        {
                            "schema": "opd2515-diag-v2",
                            "mode": "ssh+serial",
                            "build_info": "release=v0.5.0 git=64cf0770 dirty=0 build_id=64cf0770-abcd1234",
                            "meta": {
                                "repro_new_reports_count": "1",
                                "repro_new_reports": "FlClash-2026-12-21.ips",
                            },
                        }
                    ),
                    "repro-diff.txt": "=== Repro Capture Window (T0 -> T1) ===\nDuration: 5s\nNew DiagnosticReports (1): FlClash-2026-12-21.ips\n",
                    "gpu-memory-repro.json": json.dumps({"before": {"metrics": {"class_AGXBoView": 30}},
                                                          "after": {"metrics": {"class_AGXBoView": 31}},
                                                          "comparison": {"status": "matched_sample_identity",
                                                                         "delta": {"class_AGXBoView": 1}}}),
                    "klog-delta.log": big_klog,
                    "gpu-metal-log-repro.txt": big_klog,
                    "reports-summary.txt": "=== .ips Crash Overview (total=1, panics=0, distinct=1) ===\n  - FlClash count=1 latest=FlClash-2026-12-21.ips (EXC_CRASH SIGABRT)\n",
                },
            )
            out_dir = tdp / "report-out"
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(
                    [
                        "--bundle",
                        str(bundle),
                        "--title",
                        "FlClash 启动白屏",
                        "--trigger-step",
                        "打开 FlClash.app",
                        "--trigger-step",
                        "等待主窗口渲染",
                        "--frequency",
                        "always",
                        "--expected",
                        "正常显示主界面",
                        "--actual",
                        "窗口纯白并产生崩溃报告",
                        "--ai-note",
                        "日志显示 BGRA10XR 纹理格式被拒绝（待维护者确认）",
                        "--ai-agent",
                        "TestAgent",
                        "--no-network",
                        "--out-dir",
                        str(out_dir),
                        "--json",
                    ]
                )
            self.assertEqual(rc, 0)
            res = json.loads(buf.getvalue())
            self.assertTrue(res["privacy_audit_passed"])
            self.assertEqual(res["topic"], "gpu")
            self.assertEqual(res["stage"], "E")
            self.assertLessEqual(res["draft_chars"], report_issue.MAX_ISSUE_BODY_CHARS)
            self.assertLessEqual(res["web_url_chars"], report_issue.MAX_WEB_URL_CHARS)
            self.assertIn("template=bug_report.yml", res["web_url"])

            draft = Path(res["draft_md"]).read_text(encoding="utf-8")
            self.assertIn("<!-- opd2515-report: v1", draft)
            self.assertIn("topic: gpu", draft)
            self.assertIn("has_repro_window: true", draft)
            self.assertIn("1. 打开 FlClash.app", draft)
            self.assertIn("2. 等待主窗口渲染", draft)
            self.assertIn("尚未经维护者证实", draft)
            self.assertIn("klog-delta.log", draft)
            self.assertIn("GPU 内存采样", draft)
            self.assertIn("class_AGXBoView", draft)

    def test_imported_gpu_json_is_filtered_in_draft_and_gist(self) -> None:
        sample = {"identity": {"build_id": "974cccd7-clean", "boot_time_seconds": 1760000000,
                              "reported_metal_plugin": "NativeAdrenoMetal", "serialno": "SYNTHETIC-SERIAL-01"},
                   "metrics": {"wired_bytes": 4096, "class_AGXBoView": 1, "private": "SYNTHETIC-SERIAL-02",
                               "free_page_bytes": True, "class_IOMemoryMap": -1, "physical_memory_bytes": 2**64},
                   "sources": {"iokit": {"rc": 0, "status": "ok", "serialno": "SYNTHETIC-SERIAL-03"}},
                   "serialno": "SYNTHETIC-SERIAL-04"}
        second = {**sample, "metrics": {"wired_bytes": 8192, "class_AGXBoView": 3}}
        imported = json.dumps({"before": sample, "after": second,
                               "comparison": {"status": "matched_sample_identity", "delta": {
                                   "class_AGXBoView": 999, "serialno": "SYNTHETIC-SERIAL-05"}}})
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = _make_bundle(root / "fixture.zip", {
                "SUMMARY.md": "# diagnostic",
                "gpu-memory.json": json.dumps(sample),
                "gpu-memory-repro.json": imported,
            })
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(["--bundle", str(bundle), "--topic", "gpu", "--no-network",
                                        "--out-dir", str(root / "out"), "--json"])
            self.assertEqual(rc, 0)
            result = json.loads(buf.getvalue())
            self.assertTrue(result["privacy_audit_passed"])
            draft = Path(result["draft_md"]).read_text()
            self.assertNotIn("SYNTHETIC-SERIAL", draft)
            self.assertIn('"wired_bytes": 4096', draft)
            self.assertIn('"class_AGXBoView": 2', draft)
            self.assertNotIn('"class_AGXBoView": 999', draft)

            captured = {}

            def fake_run(cmd, timeout=0):
                for name in cmd[5:]:
                    f = Path(name)
                    if f.is_file():
                        captured[f.name] = f.read_text()
                return 0, "https://gist.github.com/fixture/123", ""

            with patch.object(report_issue.shutil, "which", return_value="/mock/gh"), \
                 patch.object(collect_logs, "run_cmd", side_effect=fake_run):
                report_issue._create_secret_gist({"gpu-memory-repro.json": imported,
                                                  "gpu-memory.json": json.dumps(sample)}, "fixture.zip")
            self.assertEqual(set(captured), {"gpu-memory-repro.json", "gpu-memory.json"})
            self.assertNotIn("SYNTHETIC-SERIAL", "".join(captured.values()))
            snapshot = json.loads(captured["gpu-memory.json"])
            self.assertEqual(snapshot["metrics"], {"wired_bytes": 4096, "class_AGXBoView": 1})
            self.assertEqual(snapshot["sources"], {"iokit": {"rc": 0, "status": "ok"}})
            repro = json.loads(captured["gpu-memory-repro.json"])
            self.assertEqual(repro["before"], snapshot)
            self.assertEqual(repro["comparison"], {"status": "matched_sample_identity",
                                                  "delta": {"wired_bytes": 4096, "class_AGXBoView": 2}})

    def test_gpu_import_rejects_invalid_json_and_untrusted_comparisons(self) -> None:
        identity = {"build_id": "974cccd7-clean", "boot_time_seconds": 1760000000,
                    "reported_metal_plugin": "NativeAdrenoMetal"}
        sample = {"identity": identity, "metrics": {"wired_bytes": 1024}}
        forged = {"status": "matched_sample_identity", "delta": {"wired_bytes": 999}}
        for change, expected in (({"boot_time_seconds": 1760000001}, "identity_mismatch"),
                                 ({"reported_metal_plugin": "private-plugin"}, "identity_unavailable")):
            other = {**sample, "identity": {**identity, **change}}
            raw = json.dumps({"before": sample, "after": other, "comparison": forged})
            clean = collect_logs.sanitize_gpu_memory_json(raw, repro=True)
            self.assertEqual(json.loads(clean)["comparison"], {"status": expected})
            self.assertNotIn("private-plugin", clean)
        for invalid in ("not-json", "[]", '{"metrics":false}', '{"private":"ignored"}'):
            self.assertEqual(collect_logs.sanitize_gpu_memory_json(invalid), "")
        self.assertEqual(collect_logs.sanitize_gpu_memory_json('{"before":{}}', repro=True), "")

    def test_web_prefill_sanitizes_imported_summary_before_encoding(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            summary = "# logs\nContact fixture@example.test; device at 2001:db8::42\n"
            bundle = _make_bundle(root / "fixture.zip", {"SUMMARY.md": summary})
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(["--bundle", str(bundle), "--no-network",
                                        "--out-dir", str(root / "out"), "--json"])
            self.assertEqual(rc, 0)
            result = json.loads(buf.getvalue())
            self.assertTrue(result["privacy_audit_passed"])
            fields = urllib.parse.parse_qs(urllib.parse.urlsplit(result["web_url"]).query)
            prefill = fields["summary"][0]
            self.assertNotIn("fixture@example.test", prefill)
            self.assertNotIn("2001:db8::42", prefill)
            self.assertIn("<EMAIL>", prefill)
            self.assertIn("<IPV6>", prefill)

    def test_web_prefill_is_blocked_if_actual_query_fails_audit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = _make_bundle(root / "fixture.zip", {"SUMMARY.md": "# ok\n"})
            unsafe_url = "https://github.com/x/y/issues/new?" + urllib.parse.urlencode(
                {"summary": "fixture@example.test"})
            buf = io.StringIO()
            with (patch.object(report_issue, "build_web_prefill_url", return_value=unsafe_url),
                  patch.object(report_issue, "copy_to_clipboard", return_value=False) as copy,
                  contextlib.redirect_stdout(buf)):
                rc = report_issue.main(["--bundle", str(bundle), "--submit", "web",
                                        "--no-network", "--out-dir", str(root / "out"), "--json"])
            result = json.loads(buf.getvalue())
            self.assertEqual(rc, 3)
            self.assertFalse(result["privacy_audit_passed"])
            self.assertEqual(result["submit_status"], "blocked_by_privacy_audit")
            self.assertEqual(result["web_url"], "")
            self.assertEqual((root / "out/issue-url.txt").read_text(encoding="utf-8").strip(), "")
            copy.assert_not_called()

    def test_duplicate_search_does_not_send_token_from_raw_panic_text(self) -> None:
        token = "ghp_1234567890abcdefghijklmnopQRST"
        files = {"reports-summary.txt": f"KERNEL_PANIC\npanic(cpu 0): {token} fault\n"}
        queries = report_issue.extract_search_queries("GPU fault", "gpu", files, [])
        self.assertNotIn(token, " ".join(queries))
        with (patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"),
              patch.object(collect_logs, "run_cmd", return_value=(0, "[]", "")) as run):
            report_issue.search_duplicate_issues("x/y", [token, "GPU fault"])
        self.assertEqual(run.call_count, 1)
        self.assertIn("GPU fault", run.call_args.args[0])

    def test_gist_description_is_sanitized(self) -> None:
        with (patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"),
              patch.object(collect_logs, "run_cmd", return_value=(0, "https://gist.github.com/fixture", "")) as run):
            url, err = report_issue._create_secret_gist({"SUMMARY.md": "safe"}, "fixture@example.test.zip")
        self.assertEqual(err, "")
        self.assertEqual(url, "https://gist.github.com/fixture")
        args = run.call_args.args[0]
        description = args[args.index("--desc") + 1]
        self.assertNotIn("fixture@example.test", description)
        self.assertIn("<EMAIL>", description)

    def test_gh_submit_requires_confirm_flag_and_blocks_proprietary_binary_zip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            clean_zip = _make_bundle(tdp / "clean.zip", {"SUMMARY.md": "# ok\n"})
            out1 = tdp / "o1"
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(
                    ["--bundle", str(clean_zip), "--submit", "gh", "--no-network", "--out-dir", str(out1), "--json"]
                )
            self.assertEqual(rc, 0)
            res1 = json.loads(buf.getvalue())
            self.assertEqual(res1["submit_status"], "confirmation_required")
            self.assertFalse(res1["submitted"])

            # Zip containing a forbidden proprietary firmware file must be blocked (exit 3).
            bad_zip = _make_bundle(
                tdp / "bad.zip",
                {"SUMMARY.md": "# bad\n"},
                extra_binary={"gen80900_zap.mbn": b"\x7fELF"},
            )
            out2 = tdp / "o2"
            buf2 = io.StringIO()
            with contextlib.redirect_stdout(buf2):
                rc2 = report_issue.main(
                    ["--bundle", str(bad_zip), "--submit", "gh", "--confirm", "--no-network", "--out-dir", str(out2), "--json"]
                )
            self.assertEqual(rc2, 3)
            res2 = json.loads(buf2.getvalue())
            self.assertFalse(res2["privacy_audit_passed"])
            self.assertEqual(res2["submit_status"], "blocked_by_privacy_audit")

    def test_duplicate_search_parses_gh_results_and_suggests_open_issue(self) -> None:
        gh_json = json.dumps(
            [
                {"number": 37, "title": "[Bug] Flutter FlClash 白屏", "state": "OPEN", "url": "https://github.com/x/y/issues/37", "labels": [{"name": "bug"}]},
                {"number": 6, "title": "Old closed bug", "state": "CLOSED", "url": "https://github.com/x/y/issues/6", "labels": []},
            ]
        )
        with patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"), \
             patch.object(collect_logs, "run_cmd", return_value=(0, gh_json, "")):
            dups = report_issue.search_duplicate_issues("x/y", ["FlClash"], allow_network=True)
        self.assertEqual(len(dups), 2)
        self.assertEqual(dups[0]["number"], 37)
        self.assertEqual(dups[0]["state"], "OPEN")

    def test_collect_build_env_detects_pins_mismatch_without_dumping_binary(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "board/opd2515/configs").mkdir(parents=True)
            (repo / "inputs").mkdir(parents=True)
            (repo / "board/opd2515/configs/test.pins").write_text(
                "0" * 64 + " fake_fw.mbn 12\n", encoding="utf-8"
            )
            (repo / "inputs/fake_fw.mbn").write_bytes(b"SECRET_BLOB_DATA_123456")
            stage = repo / "stage"
            stage.mkdir()
            info = collect_logs.collect_build_env(stage, repo_dir=repo)
            self.assertEqual(info.get("pins_mismatch"), "fake_fw.mbn")
            txt = (stage / "build-env.txt").read_text(encoding="utf-8")
            self.assertIn("MISMATCH fake_fw.mbn", txt)
            self.assertNotIn("SECRET_BLOB_DATA", txt)

    def test_run_cmd_ebadf_falls_back_to_posix_spawn(self) -> None:
        if not hasattr(collect_logs.os, "posix_spawn"):
            self.skipTest("posix_spawn unavailable")
        ebadf = OSError(collect_logs.errno.EBADF, "Bad file descriptor")
        with patch.object(collect_logs.subprocess, "run", side_effect=ebadf):
            rc, out, _ = collect_logs.run_cmd(["/bin/echo", "posix-spawn-fallback-ok"], timeout=5.0)
        self.assertEqual(rc, 0)
        self.assertEqual(out.strip(), "posix-spawn-fallback-ok")

    def test_search_queries_extract_firmware_filename_from_build_log(self) -> None:
        qs = report_issue.extract_search_queries(
            "本地构建校验失败",
            "build",
            {"build-log-tail.txt": "FAIL: gen80900_zap.mbn SHA-256 mismatch\n"},
            [],
        )
        self.assertIn("gen80900_zap.mbn", qs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
