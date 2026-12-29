#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for Gate C's Python test runner on arbitrary checkout paths."""
from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import preflight_audit as audit


class PreflightUnittestTests(unittest.TestCase):
    def _fixture(self, workspace: Path, name: str, source: str) -> Path:
        test_dir = workspace / name / "tests"
        test_dir.mkdir(parents=True)
        test_file = test_dir / "test_probe.py"
        test_file.write_text(source, encoding="utf-8")
        return test_file

    def _run(self, workspace: Path, test_file: Path):
        return audit._run_python_unittest("fixture", test_file, [],
                                           use_cache=False, workspace_root=workspace)

    def test_runs_test_from_dotted_checkout_without_changing_workspace_cwd(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", f"""
import os
import unittest

class Probe(unittest.TestCase):
    def test_workspace_cwd(self):
        self.assertEqual(os.path.realpath(os.getcwd()), {str(workspace.resolve())!r})
""")
            (fixture.parent / "test_unselected.py").write_text(
                "raise RuntimeError('unselected test file must not load')\n", encoding="utf-8")
            label, status, detail, cached = self._run(workspace, fixture)
            self.assertEqual((label, status, cached), ("fixture", "PASS", False), detail)
            self.assertIn("Ran 1 test", detail)

    def test_test_module_does_not_shadow_same_named_production_script(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", """
import sys
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import test_probe as production
class Probe(unittest.TestCase):
    def test_production(self):
        self.assertEqual(production.answer(), 42)
""")
            scripts = fixture.parents[1] / "scripts"
            scripts.mkdir()
            (scripts / "test_probe.py").write_text("def answer(): return 42\n", encoding="utf-8")
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "PASS", detail)
            self.assertIn("Ran 1 test", detail)

    def test_failed_test_remains_failed(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", """
import unittest
class Probe(unittest.TestCase):
    def test_failure(self):
        self.fail("fixture failure")
""")
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")
            self.assertIn("fixture failure", detail)

    def test_missing_test_file_does_not_pass(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", "# empty\n")
            fixture.unlink()
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")
            self.assertIn("missing Python test", detail)

    def test_empty_test_file_does_not_pass(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad", "# no tests\n")
            _, status, _, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")

    def test_parent_build_override_is_not_inherited(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad.v0.5.2", """
import os
import unittest
class Probe(unittest.TestCase):
    def test_default_build(self):
        self.assertNotIn("OPD_OS_BUILD", os.environ)
        self.assertEqual(os.environ["GATE_C_FIXTURE"], "kept")
""")
            with patch.dict(os.environ, {"OPD_OS_BUILD": "fixture-parent-build", "GATE_C_FIXTURE": "kept"}):
                _, status, detail, _ = self._run(workspace, fixture)
                self.assertEqual(status, "PASS", detail)
                self.assertEqual(os.environ["OPD_OS_BUILD"], "fixture-parent-build")

    def test_early_zero_exit_without_a_suite_does_not_pass(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            fixture = self._fixture(workspace, "oppo-pad", "raise SystemExit(0)\n")
            _, status, detail, _ = self._run(workspace, fixture)
            self.assertEqual(status, "FAIL")
            self.assertIn("no confirmed tests", detail)


if __name__ == "__main__":
    unittest.main(verbosity=2)
