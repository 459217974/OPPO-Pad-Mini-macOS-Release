#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Object coverage and stack budgets for drivers with split stack frames."""
from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import preflight_audit as preflight


class DisplayObjectTests(unittest.TestCase):
    def setUp(self):
        self.audit = preflight.load_driver_obj_audit()

    def check_stack(self, name, instructions):
        with patch.object(self.audit.subprocess, "check_output", side_effect=["", instructions]):
            _, peak, _, errors = self.audit._audit_one_object(Path(name), "nm", "objdump")
        return peak, errors

    def test_split_frame(self):
        for name in ("LegacyDisplayProbe.o", "NativeLegacyDisplay.late.o", "Opd2515Stage6.o", "Opd2515AudioDevice.late.o"):
            with self.subTest(name=name):
                peak, errors = self.check_stack(name, """\
0000000000000000 <_report>:
       0: d503237f      pacibsp
       4: a9ba6ffc      stp x28, x27, [sp, #-0x60]!
       8: a90167fa      stp x26, x25, [sp, #0x10]
       c: 910143fd      add x29, sp, #0x50
      10: d10703ff      sub sp, sp, #0x1c0
0000000000000020 <_other>:
      20: d10803ff      sub sp, sp, #512
""")
                self.assertEqual(peak, 544)
                self.assertEqual(errors, [f"{name}: _report stack 544 B > limit 512 B"])

    def test_save_only_and_exact_limit(self):
        peak, errors = self.check_stack("LegacyDisplayProbe.o", """\
0000000000000000 <_small>:
  str x19, [sp, #-16]!
  ldr x19, [sp], #16
0000000000000020 <_limit>:
  stp x28, x27, [sp, #-96]!
  stp x26, x25, [sp, #16]
  sub sp, sp, #416
""")
        self.assertEqual((peak, errors), (512, []))
        self.assertEqual(self.check_stack("LegacyDisplayProbe.o", "0 <_save>:\n str x19, [sp, #-16]!\n"), (16, []))

    def test_ram_block_header_page_is_not_a_local(self):
        name = "NativeRamBlock.late.o"
        with patch.object(self.audit.subprocess, "check_output", side_effect=[
            " U ___chkstk_darwin\n", """\
0000000000000000 <_attach>:
  stp x28, x27, [sp, #-96]!
  bl ___chkstk_darwin
  sub sp, sp, #0x1, lsl #12
  sub sp, sp, #96
"""]):
            _, peak, _, errors = self.audit._audit_one_object(Path(name), "nm", "objdump")
        self.assertEqual(peak, 4288)
        self.assertIn(f"{name}: _attach stack 4288 B > limit 512 B", errors)
        self.assertTrue(any("forbidden ___chkstk_darwin" in e for e in errors))

    def test_no_stack_probe_exceptions(self):
        name = "Opd2515Stage6.o"
        for code in ("", "0 <__ZN12_GLOBAL__N_116micCapReadDoneCbEyjj>:\n bl ___chkstk_darwin\n"):
            with self.subTest(code=code), patch.object(self.audit.subprocess, "check_output",
                                                       side_effect=[" U ___chkstk_darwin\n", code]):
                _, _, _, errors = self.audit._audit_one_object(Path(name), "nm", "objdump")
            self.assertTrue(any("forbidden ___chkstk_darwin" in e for e in errors))

    def test_gate_requires_all_checked_objects(self):
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            display = build / "native-legacy-display"
            display.mkdir()
            (build / "opd2515-drivers").mkdir()
            (build / "opd2515-drivers/example.o").touch()
            names = ("LegacyDisplayProbe.o", "NativeLegacyDisplay.late.o")
            (display / names[0]).touch()
            with patch.object(preflight, "BUILD_DIR", build), \
                    patch.object(preflight, "load_driver_obj_audit", return_value=self.audit), \
                    patch.object(self.audit, "audit_objects", return_value=({names[0]: 0}, 0, [])) as scan:
                errors = preflight.gate_a_binary_audit()
            self.assertIn(display / names[0], scan.call_args.args[0])
            self.assertIn(f"Gate A: required built object missing: {names[1]}", errors)
            for name in ("NativeRamBlock.late.o", "Opd2515Stage6.o", "Opd2515AudioDevice.late.o"):
                self.assertIn(f"Gate A: required built object missing: {name}", errors)


if __name__ == "__main__":
    unittest.main()
