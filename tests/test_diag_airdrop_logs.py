#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Exercise the batched AirDrop log collection without SSH or devices."""
from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import diag_airdrop as diag


class AirDropLogTests(unittest.TestCase):
    def snapshot(self, rc=0, events="", *, bad_tmp=False):
        def local(cmd, timeout):
            self.assertEqual(cmd[2], "ssh")
            with tempfile.TemporaryDirectory(prefix="airdrop logs ") as td:
                root = Path(td)
                self.assertEqual(cmd[-1].count("/usr/bin/log show"), 1)
                script = cmd[-1].replace("/usr/bin/log show", "fixture_log show")
                script = script.replace("/tmp/opd_airdrop_diag.log", "./legacy.log")
                fake = """
sysctl() { echo test; }
defaults() { echo Everyone; }
ifconfig() { echo 'awdl0: <UP,RUNNING> inet6 fe80::1%awdl0'; }
ndp() { echo 'fe80::2%awdl0 awdl0'; }
fixture_log() { printf '%s' "$EVENTS"; return "$LOG_RC"; }
"""
                env = {"PATH": "/usr/bin:/bin", "TMPDIR": str(root / "missing" if bad_tmp else root),
                       "LOG_RC": str(rc), "EVENTS": events}
                p = subprocess.run(["/bin/sh", "-c", fake + script], cwd=root, env=env,
                                   text=True, capture_output=True, timeout=timeout)
                self.assertEqual(list(root.iterdir()), [])
                return p.returncode, p.stdout, p.stderr

        with patch.object(diag, "_run", side_effect=local):
            ok, text = diag.collect_tablet_ssh_snapshot()
        self.assertTrue(ok, text)
        return text

    def layers(self, text, serial="SKIP"):
        bt = diag.LayerVerdict("L2", serial, "serial")
        link, apple, _ = diag.parse_ssh_layers(text, bt)
        return bt, link, apple

    def test_success_without_hits(self):
        bt, link, apple = self.layers(self.snapshot())
        self.assertEqual([v.status for v in (bt, link, apple)], ["GREEN"] * 3)
        self.assertEqual(bt.metrics["bt_le_scan_fail"], 0)
        self.assertEqual(link.metrics["wifip2pd_bind_fail"], 0)
        self.assertEqual(apple.metrics["necp_local_net_prohibited"], 0)

    def test_failed_log_show_is_not_a_clean_scan(self):
        for rc in (65, 127):
            with self.subTest(rc=rc):
                bt, link, apple = self.layers(self.snapshot(rc))
                for v in (bt, link, apple):
                    self.assertEqual(v.status, "YELLOW")
                    self.assertEqual(v.metrics["log_show_exit"], rc)
                self.assertIsNone(bt.metrics["bt_le_scan_fail"])
                self.assertIsNone(link.metrics["wifip2pd_bind_fail"])
                self.assertIsNone(apple.metrics["necp_local_net_prohibited"])
                self.assertTrue(link.metrics["awdl0_up_running"])

    def test_partial_results_keep_positive_evidence(self):
        text = self.snapshot(65, "Failed to bind to awdl0\nLocal network prohibited\n")
        bt, link, apple = self.layers(text, "RED")
        self.assertEqual([v.status for v in (bt, link, apple)], ["RED"] * 3)
        self.assertEqual(link.metrics["wifip2pd_bind_fail"], 1)
        self.assertEqual(apple.metrics["necp_local_net_prohibited"], 1)
        self.assertIsNone(apple.metrics["ids_status_6001"])

    def test_missing_exit_status_cannot_clear_prior_evidence(self):
        text = self.snapshot().replace("log_show_exit=0", "")
        for status in ("GREEN", "RED"):
            bt, link, apple = self.layers(text, status)
            self.assertEqual(bt.status, "RED" if status == "RED" else "YELLOW")
            self.assertEqual([link.status, apple.status], ["YELLOW", "YELLOW"])

    def test_unavailable_file_and_incomplete_counts(self):
        self.assertEqual([v.status for v in self.layers(self.snapshot(bad_tmp=True))], ["YELLOW"] * 3)
        text = self.snapshot().replace("bt_le_scan_fail=0", "bt_le_scan_fail=unknown")
        self.assertEqual([v.status for v in self.layers(text)], ["YELLOW", "GREEN", "GREEN"])


if __name__ == "__main__":
    unittest.main()
