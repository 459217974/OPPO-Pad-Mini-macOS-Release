# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Every `s6 wifi` command that the Wi-Fi driver handles must pass the command list in Opd2515Stage6.cpp."""
from __future__ import annotations

from pathlib import Path
import re
import unittest

PKG = Path(__file__).resolve().parents[1] / "board/opd2515/package"


def unreachable(stage6: str, wifi: str) -> list[str]:
    """Commands compared in `wifi` that the branch for opd2515_wifi_run_cmd() in `stage6` does not let through."""
    end = stage6.index("cmd = kS6WifiDatapath")
    branch = stage6[stage6.rindex("} else if (", 0, end):end]
    whole = set(re.findall(r'strcmp\(arg, "wifi ([^"]*)"\) == 0', branch))
    prefixes = []
    for text, size in re.findall(r'strncmp\(arg, "(wifi [^"]*)", (\d+)\) == 0', branch):
        prefixes.append(text[:int(size)][len("wifi "):])
    commands = set(re.findall(r'strn?cmp\(subcmd, "([^"]*)"', wifi))
    return sorted(c for c in commands if c not in whole and not any(c.startswith(p) for p in prefixes))


class S6WifiDispatchTest(unittest.TestCase):
    def test_current_sources(self):
        wifi = (PKG / "Opd2515Wifi.cpp").read_text()
        self.assertIn('strcmp(subcmd, "link gone")', wifi)
        self.assertEqual(unreachable((PKG / "Opd2515Stage6.cpp").read_text(), wifi), [])

    def test_finds_a_command_that_is_not_let_through(self):
        stage6 = ('} else if (strcmp(arg, "wifi link") == 0 || strncmp(arg, "wifi ps ", 8) == 0) {\n'
                  '    cmd = kS6WifiDatapath;')
        wifi = 'strcmp(subcmd, "link") strcmp(subcmd, "link gone") strcmp(subcmd, "ps on") strncmp(subcmd, "scan ", 5)'
        self.assertEqual(unreachable(stage6, wifi), ["link gone", "scan "])


if __name__ == "__main__":
    unittest.main()
