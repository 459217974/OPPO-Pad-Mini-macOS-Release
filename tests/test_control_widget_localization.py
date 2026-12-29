#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check WidgetKit and App Intents localization keys against the Swift compiler."""
from __future__ import annotations

import json
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1] / "tools/tablet/OPDTouchControl"
MODULE = "OPDTouchControlWidget"


def strings(language: str, table: str) -> dict[str, str]:
    path = ROOT / "WidgetResources" / f"{language}.lproj" / f"{table}.strings"
    raw = subprocess.check_output(["plutil", "-convert", "json", "-o", "-", str(path)])
    return json.loads(raw)


@unittest.skipUnless(sys.platform == "darwin", "Requires the macOS SDK and Apple plutil")
class ControlWidgetLocalizationTests(unittest.TestCase):
    def test_app_localizations(self) -> None:
        for app, english, chinese in [
            (ROOT, "OPPO Pad Control Center", "OPPO Pad 控制中心"),
            (ROOT.parent / "OPDKeyboard", "OPPO Pad Keyboard", "OPPO Pad 键盘"),
        ]:
            script = (app / "build_and_install.sh").read_text(encoding="utf-8")
            plists = re.findall(r"<<'PLIST'\n(.*?)\nPLIST", script, re.DOTALL)
            self.assertEqual(len(plists), 2 if app == ROOT else 1)
            for src in plists:
                info = plistlib.loads(src.encode())
                self.assertEqual(info["CFBundleDevelopmentRegion"], "zh-Hans")
                self.assertEqual(set(info["CFBundleLocalizations"]), {"zh-Hans", "en"})
            for lang, expected in [("en", english), ("zh-Hans", chinese)]:
                path = app / "Resources" / f"{lang}.lproj" / "InfoPlist.strings"
                raw = subprocess.check_output(["plutil", "-convert", "json", "-o", "-", str(path)])
                labels = json.loads(raw)
                self.assertEqual(labels["CFBundleName"], expected)
                self.assertEqual(labels["CFBundleDisplayName"], expected)

    def test_widget_localizations_match_swift_literals(self):
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([
                "xcrun", "--sdk", "macosx", "swiftc", "-parse-as-library", "-application-extension",
                "-target", "arm64-apple-macos26.0", "-module-name", MODULE,
                "-emit-localized-strings", "-emit-localized-strings-path", td,
                "-emit-object", str(ROOT / f"{MODULE}.swift"), "-o", str(Path(td) / "widget.o"),
            ], check=True)
            metadata = json.loads((Path(td) / f"{MODULE}.stringsdata").read_text(encoding="utf-8"))
        keys = {row["key"] for row in metadata["tables"]["Localizable"]}
        self.assertIn("已锁 %lld°", keys)
        self.assertIn("限充 %lld%%", keys)
        zh = strings("zh-Hans", "Localizable")
        en = strings("en", "Localizable")
        self.assertEqual(zh, {key: key for key in keys})
        self.assertEqual(set(en), keys)
        for key in keys:
            with self.subTest(key=key):
                self.assertTrue(en[key].strip())
                self.assertNotRegex(en[key], r"[\u4e00-\u9fff]")
                self.assertEqual(re.findall(r"%lld|%%|%", en[key]), re.findall(r"%lld|%%|%", key))
        self.assertEqual(strings("zh-Hans", "InfoPlist")["CFBundleDisplayName"], "OPPO Pad 控制项")
        self.assertEqual(strings("en", "InfoPlist")["CFBundleDisplayName"], "OPPO Pad Controls")


if __name__ == "__main__":
    unittest.main()
