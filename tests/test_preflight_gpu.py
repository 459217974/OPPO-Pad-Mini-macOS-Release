#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Checks for GPU firmware in the current driver build report."""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import preflight_audit as audit


class GPUFirmwareReportTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        self.out = root / "native-legacy-display"
        self.out.mkdir()
        self.report = self.out / "build-report.json"
        self.archive = self.out / "libNativeLegacyDisplay.late.a"
        self.obj = root / "opd2515-drivers/Opd2515GpuFirmware.o"
        self.obj.parent.mkdir()
        self.obj.write_bytes(b"GPU firmware test object")
        subprocess.run(["ar", "-rcS", self.archive, self.obj], check=True)
        self.pins = {"gmu": [("a" * 64, 1)], "sqe": [("b" * 64, 2)],
                     "zap": [("c" * 64, 3), ("d" * 64, 4)]}
        self.entries = {name: {"sha256": choices[0][0], "bytes": choices[0][1]}
                        for name, choices in self.pins.items()}

    def errors(self):
        return audit._gpu_firmware_report_errors(self.out, self.obj, self.pins)

    def record(self):
        digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.report.write_text(json.dumps({"archive_sha256": digest, "gpu_firmware_pinned": self.entries}))

    def test_each_allowed_pair(self):
        for digest, size in self.pins["zap"]:
            self.entries["zap"] = {"sha256": digest, "bytes": size}
            self.record()
            self.assertEqual(self.errors(), [])

    def test_missing_partial_or_invalid_report(self):
        self.assertTrue(self.errors())
        for text in ("", "[]", "{}", "[" * 2048, '{"gpu_firmware_pinned":{}}'):
            self.report.write_text(text)
            self.assertTrue(self.errors())
        for name in self.pins:
            value = self.entries.pop(name)
            self.record()
            self.assertTrue(self.errors())
            self.entries[name] = value

    def test_invalid_entry_or_mixed_alternatives(self):
        for wrong in (None, [], {}, {"sha256": "c" * 64, "bytes": 4}, {"sha256": "d" * 64, "bytes": 3}):
            self.entries["zap"] = wrong
            self.record()
            self.assertTrue(self.errors())

    def test_duplicate_fields_are_not_last_value_wins(self):
        self.record()
        data = self.report.read_text()
        for field, other in (("gpu_firmware_pinned", "{}"), ("archive_sha256", '""'),
                             ("gmu", "{}"), ("bytes", "0"), ("sha256", '""')):
            key = json.dumps(field) + ":"
            self.report.write_text(data.replace(key, key + other + "," + key, 1))
            self.assertTrue(self.errors(), field)

    def test_different_or_missing_archive(self):
        self.record()
        self.archive.write_text("different")
        self.assertTrue(self.errors())
        self.archive.unlink()
        self.assertTrue(self.errors())

    def test_report_alone_cannot_supply_the_archive_member(self):
        self.archive.unlink()
        unrelated = self.out / "Other.o"
        unrelated.write_bytes(self.obj.read_bytes())
        subprocess.run(["ar", "-rcS", self.archive, unrelated], check=True)
        self.record()
        self.assertTrue(self.errors())

    def test_duplicate_member(self):
        subprocess.run(["ar", "-qS", self.archive, self.obj], check=True)
        self.record()
        self.assertTrue(self.errors())

    def test_stale_member_or_missing_object(self):
        self.record()
        self.obj.write_bytes(b"inconsistent replacement")
        self.assertTrue(self.errors())
        self.obj.unlink()
        self.assertTrue(self.errors())

    def test_empty_member(self):
        self.obj.write_bytes(b"")
        subprocess.run(["ar", "-rcS", self.archive, self.obj], check=True)
        self.record()
        self.assertTrue(self.errors())

    def test_invalid_archive(self):
        self.archive.write_bytes(b"invalid archive")
        self.record()
        self.assertTrue(self.errors())


if __name__ == "__main__":
    unittest.main()
