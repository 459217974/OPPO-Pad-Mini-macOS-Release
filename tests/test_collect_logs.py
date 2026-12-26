#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only regression tests for sanitized diagnostic archive output."""
from __future__ import annotations

import contextlib
import io
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from subprocess import run as run_process
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import collect_logs


class CollectLogsTests(unittest.TestCase):
    def test_ipv6_redaction_handles_compressed_and_mapped_addresses(self) -> None:
        samples = {
            "fe80::abcd:1234%en5": "<LINK_LOCAL_V6%en5>",
            "2001:db8::1234": "<IPV6>",
            "::ffff:192.0.2.10": "<IPV6>",
            "2001:db8:0:0:abcd:0:0:1": "<IPV6>",
        }
        for address, expected in samples.items():
            with self.subTest(address=address):
                self.assertEqual(collect_logs.sanitize_text(f"address=[{address}]"),
                                 f"address=[{expected}]")
        self.assertEqual(collect_logs.sanitize_text("remote 2001:db8::1."), "remote <IPV6>.")
        self.assertEqual(collect_logs.sanitize_text("time=12:34:56.789 kernel=27.3 status=OK"),
                         "time=12:34:56.789 kernel=27.3 status=OK")

    def test_wifi_join_history_redacts_failure_stages(self) -> None:
        # Opd2515WifiDiagProto.h stage names and Opd2515Wifi.cpp wifi_diag history.
        raw = ("hist=[#1:NO_AP/3@0(a0,e0/0)'Lab Home' #2:EAPOL_TO/1@5180(a2,e1/0)'Guest' "
               "#3:OK/0@5180(a2,e2/2)'Cafe token=1']\nnext=42")
        expected = ("hist=[#1:NO_AP/3@0(a0,e0/0)'<SSID>' #2:EAPOL_TO/1@5180(a2,e1/0)'<SSID>' "
                    "#3:OK/0@5180(a2,e2/2)'<SSID>']\nnext=42")
        self.assertEqual(collect_logs.sanitize_text(raw), expected)
        self.assertEqual(collect_logs.sanitize_text(expected), expected)

        clipped = "#4:NO_AP/0@0(a0,e0/0)'partial\r\n#5:OK/0@5180(a2,e2/2)'Guest'"
        self.assertEqual(collect_logs.sanitize_text(clipped),
                         "#4:NO_AP/0@0(a0,e0/0)'<SSID>\r\n#5:OK/0@5180(a2,e2/2)'<SSID>'")

    def test_wifi_console_redacts_raw_ssids(self) -> None:
        # Opd2515Wifi.cpp prints the raw SSID in these two console records.
        link = "[wifi] WPA2-PSK 4-WAY COMPLETE! Link UP ("
        status = "[wifi] state=6 mgmt=1(drop=0/0/0/0,offCh=0) ssid="
        tail = ", 5180 MHz, bw=80 he=1 pmf=1 igtk=1 AID=3)\r\n"
        stats = " freq=5180 bw=80 he=1 akm=2 pmf=1 igtk=1 rssi=-44\r\n"
        raw = link + "Lab (East), token=1" + tail + status + "'Pat's Desk'" + stats
        clean = link + "<SSID>" + tail + status + "<REDACTED>" + stats
        self.assertEqual(collect_logs.sanitize_text(raw), clean)
        self.assertEqual(collect_logs.sanitize_text(clean), clean)
        clipped = link + "Partial,\r\n" + status + "'Pat's\r\nnext=42"
        self.assertEqual(collect_logs.sanitize_text(clipped),
                         link + "<SSID>\r\n" + status + "<REDACTED>\r\nnext=42")

        # An intact 32-byte SSID can contain line breaks. A clipped record must
        # not borrow an unrelated frequency on the next line.
        multi = link + "Desk,\nEast" + tail + status + "'Pat's\nDesk'" + stats
        self.assertEqual(collect_logs.sanitize_text(multi), clean)
        self.assertEqual(collect_logs.sanitize_text(link + "Room\r\nnext=42, 2412 MHz, bw=20 he=1"),
                         link + "<SSID>\r\nnext=42, 2412 MHz, bw=20 he=1")

        self.assertEqual(collect_logs.sanitize_text("Link UP (Lab\nDesk, 2422 MHz)"),
                         "Link UP (<SSID>, 2422 MHz)")

    def test_wifi_scan_redacts_ssids_and_airportd_link(self) -> None:
        # Opd2515Wifi.cpp scan table and Opd2515WifiNet.cpp onConnectDone.
        scan = "[wifi]  1  -47  5180   36  WPA/WPA2    "
        link = "[wifi-net] link UP posted to en0 + airportd (connId=7 ssid="
        raw = (scan + "02:00:00:00:00:01  Lab, North\r\n"
               + scan + "<MAC>  Desk\nEast\r\n"
               + link + "'Pat's Room' freq=5180)\r\n")
        clean = (scan + "<MAC>  <SSID>\r\n") * 2 + link + "<REDACTED> freq=5180)\r\n"
        self.assertEqual(collect_logs.sanitize_text(raw), clean)
        self.assertEqual(collect_logs.sanitize_text(clean), clean)
        # Old archives can contain only the replacement and an exposed suffix.
        self.assertEqual(collect_logs.sanitize_text(link + "<REDACTED>s Room' freq=5180)\n"),
                         link + "<REDACTED> freq=5180)\n")
        self.assertEqual(collect_logs.sanitize_text(link + "'Pat's\nRoom' freq=5180)\n"),
                         link + "<REDACTED> freq=5180)\n")
        self.assertEqual(collect_logs.sanitize_text(link + "'Cut's' freq=7) Private\r\nnext=42"),
                         link + "<REDACTED>\r\nnext=42")
        self.assertEqual(collect_logs.sanitize_text(scan + "<MAC>  Lab\nnext=42"),
                         scan + "<MAC>  <SSID>\nnext=42")

    def test_host_home_paths(self) -> None:
        inputs = {
            r"repo=C:\Users\Fixture Owner\Projects\opd": r"repo=C:\Users\<user>\Projects\opd",
            "repo=C:/Users/Fixture Owner/Projects/opd": "repo=C:/Users/<user>/Projects/opd",
            "tool.ssh=/home/fixture-owner/bin/ssh": "tool.ssh=/home/<user>/bin/ssh",
            "repo=/Users/fixture-owner/src/opd": "repo=/Users/<user>/src/opd",
            "repo=/Users/Shared/opd": "repo=/Users/Shared/opd",
        }
        for raw, expected in inputs.items():
            with self.subTest(raw=raw):
                self.assertEqual(collect_logs.sanitize_text(raw), expected)

    @unittest.skipUnless(Path("/bin/sh").is_file(), "requires a POSIX shell")
    def test_wifi_topic_queries_each_interface_even_if_one_is_missing(self) -> None:
        # macOS ifconfig accepts one interface per status query. Issue #80
        # recorded "ifconfig: awdl0: bad value" for the two-argument form.
        stubs = """
ifconfig() {
    echo "call ifconfig $# $*"
    if [ "$#" -ne 1 ]; then echo "ifconfig: $2: bad value" >&2; return 1; fi
    if [ "$1" = "$MISSING" ]; then echo "missing $1" >&2; return 1; fi
    echo "$1: status: active"
}
sysctl() { echo "call sysctl $# $*"; }
"""
        script = collect_logs._topic_shell_script("wifi")
        for missing in ("", "en0", "awdl0"):
            with self.subTest(missing=missing):
                # No host tools or live interfaces. Exercise the production shell
                # fragment with errexit enabled for the partial failures.
                result = run_process(
                    ["/bin/sh", "-ec" if missing else "-c", stubs + script],
                    env={"PATH": "/nonexistent", "MISSING": missing},
                    capture_output=True, text=True, timeout=5,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual([s for s in result.stdout.splitlines() if s.startswith("call ")], [
                    "call ifconfig 1 en0", "call ifconfig 1 awdl0",
                    "call sysctl 2 -n kern.opd2515.wifi_diag",
                ])
                for iface in ("en0", "awdl0"):
                    expected = f"missing {iface}" if iface == missing else f"{iface}: status: active"
                    self.assertIn(expected, result.stdout)

    def test_archive_omits_ssh_target_and_host_from_error(self) -> None:
        target = "fixture-owner@lab-pad"
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "diag.zip"
            error = f"ssh: connect to host lab-pad port 22: Connection refused\n{target}: Permission denied"
            with patch.object(collect_logs, "discover_serial_ports", return_value=[]), \
                 patch.object(collect_logs.shutil, "which", return_value=None), \
                 patch.object(collect_logs, "collect_host_info", return_value=r"repo=C:\Users\Fixture Owner\opd"), \
                 patch.object(collect_logs, "run_cmd", return_value=(255, "", error)), \
                 contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(collect_logs.main(["--ssh", target, "--out", str(out)]), 0)
            with zipfile.ZipFile(out) as archive:
                members = {Path(name).name: archive.read(name).decode("utf-8") for name in archive.namelist()}
            joined = "\n".join(members.values())
            for private in ("fixture-owner", "Fixture Owner", "lab-pad"):
                self.assertNotIn(private, joined)
            self.assertIn("Connection refused", members["ssh-diag.txt"])
            self.assertIn("Permission denied", members["ssh-diag.txt"])
            self.assertIn("ssh_rc**: `255`", members["SUMMARY.md"])


    def test_successful_ssh_capture_redacts_all_saved_logs(self) -> None:
        target = "fixture-owner@lab-pad"
        reports_payload = (
            '{"summary": "proc=WeChat path=/Users/fixture-owner/app exc=EXC_BAD_ACCESS", '
            '"raw_crashes": {"WeChat-2026.ips": "{\\"procPath\\": \\"/Users/fixture-owner/WeChat\\"}"}}'
        )
        captures = [
            (0, f"macOS 27.3 on {target}", ""),
            (0, "peer=[2001:db8::1234] status=OK", ""),
            (0, "target=lab-pad log=pen-connected", ""),
            (0, "=== ps ===\n100 1 S 1.0 0.5 4096 00:10 /Users/fixture-owner/app", ""),
            (0, "2026-12-21 native-metal: ok on lab-pad", ""),
            (0, "2026-12-21 NativeAdrenoMetal info on lab-pad", ""),
            (0, reports_payload, ""),
        ]
        with tempfile.TemporaryDirectory() as td, patch.object(collect_logs, "run_cmd", side_effect=captures) as run:
            stage = Path(td)
            result = collect_logs.collect_ssh(target, stage)
            self.assertEqual(result["ssh_rc"], "0")
            self.assertEqual(result["ssh_target"], "<SSH_ENDPOINT>")
            self.assertEqual(result["raw_crashes_count"], "1")
            self.assertIn("ls -lan", run.call_args_list[0].args[0][-1])
            self.assertIn("macOS 27.3", (stage / "ssh-diag.txt").read_text(encoding="utf-8"))
            self.assertEqual((stage / "klog-current.log").read_text(encoding="utf-8"),
                             "peer=[<IPV6>] status=OK")
            self.assertEqual((stage / "companion-logs.txt").read_text(encoding="utf-8"),
                             "target=<SSH_ENDPOINT> log=pen-connected")
            self.assertIn("/Users/<user>/app", (stage / "process-snapshot.txt").read_text(encoding="utf-8"))
            self.assertIn("native-metal: ok on <SSH_ENDPOINT>", (stage / "unified-log-5m.txt").read_text(encoding="utf-8"))
            self.assertIn("NativeAdrenoMetal info on <SSH_ENDPOINT>", (stage / "gpu-metal-log.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/app", (stage / "reports-summary.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/WeChat", (stage / "crashes" / "WeChat-2026.ips").read_text(encoding="utf-8"))

    def test_link_local_ssh_cmd_uses_ipv6_and_skips_known_hosts(self) -> None:
        cmd = collect_logs._build_ssh_base_cmd("macos@fe80::1234%en18")
        self.assertIn("-6", cmd)
        self.assertIn("StrictHostKeyChecking=no", cmd)
        self.assertIn("UserKnownHostsFile=/dev/null", cmd)
        self.assertNotIn("composedMessage", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("eventMessage CONTAINS", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("NativeAdrenoMetal", collect_logs.GPU_METAL_LOG_PREDICATE)


if __name__ == "__main__":
    unittest.main(verbosity=2)
