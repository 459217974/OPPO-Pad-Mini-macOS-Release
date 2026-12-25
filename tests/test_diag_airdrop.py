#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for the serial parser of scripts/diag_airdrop.py.

The status lines are rendered from the format strings in the driver sources, so a field added there
that the parser cannot read fails here instead of silently turning the layer into SKIP."""
from __future__ import annotations

import contextlib
import io
import re
import sys
import unittest
from pathlib import Path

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


def madv(**fields: int) -> da.LayerVerdict:
    return da.parse_serial_layers(render("Opd2515Bluetooth.c", "[bt] ble_madv: ", **fields))[1]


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
        # Bluetooth on, nothing to advertise
        self.assertEqual(madv(enSlots=0, hwOn=0).status, "GREEN")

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


if __name__ == "__main__":
    unittest.main()
