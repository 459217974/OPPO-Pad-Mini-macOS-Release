#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for the serial parser of scripts/diag_airdrop.py.

The status lines are rendered from the format strings in the driver sources, so a field added there
that the parser cannot read fails here instead of silently turning the layer into SKIP."""
from __future__ import annotations

import contextlib
import io
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import diag_airdrop as da

PACKAGE = ROOT / "board/opd2515/package"


def render(source: str, start: str, **fields: int) -> str:
    """The driver's line starting with `start`: named fields get the given value, all others 0."""
    text = (PACKAGE / source).read_text(encoding="utf-8")
    fmt = re.search(r'"(' + re.escape(start) + r'[^"]*)\\r\\n"', text)
    assert fmt, f"{source} no longer prints a line starting with {start!r}"
    line = fmt.group(1)
    for key, value in fields.items():
        line, n = re.subn(rf"(\b{key}=(?:0x)?)%\w+", lambda m: m.group(1) + str(value), line, count=1)
        assert n == 1, f"{source}: no field {key} in {start!r}"
    return re.sub(r"%0?\d*(?:ll)?[duxs]", "0", line) + "\r\n"


def snapshot(state: int = 0, **fields: int) -> str:
    """The advertising and transaction lines of one `bt vsc`."""
    return render("Opd2515Bluetooth.c", "[bt] ble_madv: ", **fields) + render("Opd2515Bluetooth.c", "[bt] ble_txn: ", state=state)


def l2_of(*snapshots: str) -> da.LayerVerdict:
    return da.parse_serial_layers("".join(snapshots))[1]


def madv(state: int = 0, **fields: int) -> da.LayerVerdict:
    """The verdict when every snapshot looks the same."""
    return l2_of(*[snapshot(state, **fields)] * da.BT_SNAPSHOTS)


class DiagAirdropTests(unittest.TestCase):
    def test_bt_status_line(self) -> None:
        l2 = madv(enSlots=2, hwOn=1, tx=40, ccOk=39, ccErr=0, hwScan=1, hostScan=1)
        self.assertEqual(l2.status, "GREEN")
        self.assertEqual(l2.findings, [])
        for key, value in {"enSlots": 2, "hwOn": 1, "tx": 40, "ccOk": 39, "ccErr": 0, "hwScan": 1, "hostScan": 1}.items():
            self.assertEqual(l2.metrics[f"madv_{key}"], value, key)
        self.assertEqual(madv(enSlots=1, hwOn=1, ccErr=3).status, "YELLOW")
        self.assertEqual(da.parse_serial_layers("[wifi] freq=5200\r\n")[1].status, "SKIP")

    def test_advertising_and_scanning_must_match_the_host(self) -> None:
        self.assertEqual(madv(enSlots=1, hwOn=0).status, "YELLOW")
        self.assertEqual(madv(enSlots=1, hwOn=1, hostScan=1, hwScan=0).status, "YELLOW")
        # A command under way explains the difference
        self.assertEqual(madv(enSlots=1, hwOn=0, q=2).status, "GREEN")
        self.assertEqual(madv(enSlots=1, hwOn=1, hostScan=1, hwScan=0, madvP=1).status, "GREEN")
        self.assertEqual(madv(enSlots=1, hwOn=0, state=1).status, "GREEN")
        # Bluetooth on, nothing to advertise
        self.assertEqual(madv(enSlots=0, hwOn=0).status, "GREEN")

    def test_a_pause_in_one_snapshot_is_not_a_stall(self) -> None:
        on = snapshot(enSlots=1, hwOn=1, hostScan=1, hwScan=1)
        adv_off = snapshot(enSlots=1, hwOn=0, hostScan=1, hwScan=1)
        scan_off = snapshot(enSlots=1, hwOn=1, hostScan=1, hwScan=0)
        for snaps in ((adv_off, on, on), (on, on, adv_off), (adv_off, on, adv_off), (adv_off, scan_off, on),
                      (adv_off, scan_off)):
            l2 = l2_of(*snaps)
            self.assertEqual((l2.status, l2.findings), ("GREEN", []))
        l2 = l2_of(adv_off, adv_off, adv_off)
        self.assertEqual(l2.status, "YELLOW")
        self.assertEqual(len(l2.findings), 1)
        # A session cut short after the first snapshot proves neither
        self.assertEqual(l2_of(adv_off).status, "SKIP")
        self.assertEqual(l2_of(on).status, "GREEN")

    def test_snapshots_are_further_apart_than_the_driver_pauses(self) -> None:
        header = (PACKAGE / "Opd2515BtProto.h").read_text(encoding="utf-8")
        for name in ("OPD_BT_ADV_ROTATE_MS", "OPD_BT_TXN_RETRY_MS"):
            pause = re.search(rf"#define {name}\s+(\d+)u", header)
            assert pause, name
            self.assertGreater(da.BT_SNAPSHOT_GAP_SEC * 1000, int(pause.group(1)), name)
        with mock.patch.object(da, "_run", return_value=(0, "[bt] up=1", "")) as run:
            self.assertTrue(da.collect_serial_snapshot()[0])
        cmd = run.call_args.args[0]
        steps = [cmd[i + 1] for i, arg in enumerate(cmd) if arg == "--step"]
        self.assertEqual(cmd.count("--step"), sum(step.startswith(("send:", "sleep:")) for step in steps))
        sent = [i for i, step in enumerate(steps) if step == "send:bt vsc"]
        self.assertEqual(len(sent), da.BT_SNAPSHOTS)
        for i in sent:
            self.assertEqual(steps[i + 1], f"sleep:{da.BT_SNAPSHOT_GAP_SEC}")
        self.assertIn("send:sys health", steps)

    def test_repeated_error_table_is_counted_once(self) -> None:
        l2 = l2_of(*(snapshot(enSlots=1, hwOn=1) + f"[bt]   err[00] op=0x2005 st=0x0c cnt={n} softFix=0\r\n" for n in (4, 5, 6)))
        self.assertEqual(l2.metrics["hci_errs"], [{"op": "0x2005", "st": "0x0c", "cnt": 6}])
        self.assertEqual((l2.status, len(l2.findings)), ("RED", 1))

    def test_wifi_and_awdl_status_lines(self) -> None:
        text = (
            render("Opd2515Wifi.cpp", "[wifi] state=", freq=5200, bw=80, he=1)
            + render("Opd2515Wifi.cpp", "[awdl] en=", en=1, cr=1, st=1, up=1, freq=5745, bw=80)
            + render("Opd2515Wifi.cpp", "[awdl] stats: ", tx_data=7, rx_data=5, rec=1)
        )
        # The MAC address and the channel number are zeros of the wrong width after rendering
        text = text.replace("mac=0:0:0:0:0:0", "mac=02:00:00:00:00:01")
        l1 = da.parse_serial_layers(text)[0]
        for key, value in {"en0_freq": 5200, "en0_bw": 80, "en0_he": 1, "awdl_en": 1, "vdev1_up": 1, "awdl_freq": 5745,
                           "tx_data": 7, "rx_data": 5, "vdev1_rec": 1}.items():
            self.assertEqual(l1.metrics.get(key), value, key)

    def test_built_in_self_test(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(da.run_self_test(), 0)


# Opd2515Wifi.cpp (s6 wifi status / awdl status) and Opd2515HwMon.cpp (sys health).
RADIO = (
    "[wifi] diag: v=1 st=4 h=0xffff att=1\r\n"
    "[awdl] en=1 vdev1(cr=1 st=1 up=1) freq=5745(ch149,bw=80) mac=02:00:00:00:00:01 tsfCal=1\r\n"
)
HEALTH = "[sys] health: uptime=120ms subsys=5 fault_mask=0x0 smmu_err={} cb=[0:0x0 3:0x0]\r\n"


class AirDropTests(unittest.TestCase):
    def dashboard(self, console):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(da, "_run", side_effect=console), \
             mock.patch.object(da, "collect_host_snapshot", return_value={}), contextlib.redirect_stdout(io.StringIO()), \
             mock.patch.object(sys, "argv", ["diag_airdrop.py", "--skip-ssh", "--out-dir", td]):
            code = da.main()
            result = json.loads((Path(td) / "diag_summary.json").read_text())
            return code, result["verdicts"][0]

    def test_dashboard_requests_health_and_reports_fault(self) -> None:
        def console(cmd, timeout):
            self.assertEqual(Path(cmd[1]).name, "usb_console.py")
            # Only the command handled by the production console emits this ledger.
            reply = HEALTH.format(1) if "send:sys health" in cmd else ""
            return 0, RADIO + reply, ""

        code, layer = self.dashboard(console)
        self.assertEqual((code, layer["status"]), (2, "RED"))
        self.assertEqual(layer["metrics"]["smmu_err"], 1)

    def test_high_error_rate_does_not_mask_a_firmware_assert(self) -> None:
        # AWDL stats may arrive without a status line. A warning must never lower a hard failure.
        stats = ("[awdl] stats: rx_psf=1 rx_mif=1 tx_psf=1 tx_mif=1 "
                 "tx_data=1 rx_data=1 comp=20/5 rec=0\r\n")
        for prefix, expected in (("", (0, "YELLOW")), ("cmnos_assert\r\n", (2, "RED"))):
            def console(cmd, timeout):
                return 0, prefix + stats + HEALTH.format(0), ""

            code, layer = self.dashboard(console)
            self.assertEqual((code, layer["status"]), expected)
            self.assertTrue(any("High AWDL" in msg for msg in layer["findings"]))

    def test_health_alone_cannot_establish_awdl_state(self) -> None:
        for count, status in ((0, "YELLOW"), (1, "RED")):
            layer = da.parse_serial_layers(HEALTH.format(count))[0]
            self.assertEqual(layer.status, status)
            self.assertNotIn("AWDL vdev1 inactive", " ".join(layer.findings))

    def test_keep_peak_and_require_a_system_sample_for_green(self) -> None:
        trace = RADIO + HEALTH.format(0) + "[sys] snap: uptime_ms=121 smmu_err=2\r\n" + HEALTH.format(0)
        layer = da.parse_serial_layers(trace)[0]
        self.assertEqual(layer.status, "RED")
        self.assertEqual(layer.metrics["smmu_err"], 2)
        self.assertEqual(da.parse_serial_layers(RADIO + HEALTH.format(0))[0].status, "GREEN")
        for extra in ("", "[wifi] ssid='smmu_err=1'\n", HEALTH.format("0x1"),
                      HEALTH.format("-1"), HEALTH.format(2**32), HEALTH.format("9" * 5000)):
            layer = da.parse_serial_layers(RADIO + extra)[0]
            self.assertEqual(layer.status, "YELLOW")
            self.assertNotIn("smmu_err", layer.metrics)
        self.assertEqual(da.parse_serial_layers(RADIO.replace("up=1", "up=0"))[0].status, "RED")
        self.assertEqual(da.parse_serial_layers("")[0].status, "SKIP")


if __name__ == "__main__":
    unittest.main()
