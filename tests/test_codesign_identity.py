#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Signing identity of every build that signs with a certificate: only the team in expectedTeamID, or OPD_CODESIGN_ID.

`security` and `codesign` are fakes on PATH; the keychain is never read and nothing is signed. The build scripts run
in a scratch copy of the tree with PATH holding only the fakes and a few text tools, so a script stops at its first
compiler, `rm` or `mkdir` call, and the tests look at what it chose before that.
"""
from __future__ import annotations

import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
HELPER = "scripts/codesign_identity.sh"
UPDATER_CORE = "tools/tablet/OPDUpdater/OPDUpdaterCore.swift"
OTHER_TEAM = "ZZZZZZZZZ1"
# Every script that signs with a certificate, with the arguments of a run that builds and signs ({out} is a scratch
# output directory).
SIGNING_SCRIPTS = {
    "scripts/package_companions.sh": ["--only", "hwcheck"],
    "tools/tablet/OPDCamera/build_and_install.sh": ["--build-only"],
    "tools/tablet/OPDInputMethod/build_and_install.sh": ["{out}"],
    "tools/tablet/OPDKeyboard/build_and_install.sh": ["{out}"],
    "tools/tablet/OPDMark/build.sh": ["--out", "{out}"],
    "tools/tablet/OPDPenBridge/build_and_install.sh": [],
    "tools/tablet/OPDTouchControl/build_and_install.sh": ["{out}"],
    "tools/tablet/OPDUnlock/build_and_install.sh": ["{out}"],
    "tools/tablet/OPDUpdater/build_and_install.sh": ["{out}"],
}
# The only real programs on PATH while a build script runs.
TEXT_TOOLS = ("bash", "sed", "awk", "head", "dirname", "cat")

sys.path.insert(0, str(ROOT / "scripts"))
import companion_freshness as cf  # noqa: E402


def project_team() -> str:
    m = re.search(r'expectedTeamID = "([A-Z0-9]{10})"', (ROOT / UPDATER_CORE).read_text(encoding="utf-8"))
    assert m, f"no expectedTeamID in {UPDATER_CORE}"
    return m.group(1)


TEAM = project_team()
PROJECT_DEVID = f"Developer ID Application: Example Project Maintainer ({TEAM})"
OTHER_DEVID = f"Developer ID Application: Example Other Company ({OTHER_TEAM})"
OTHER_APPLE_DEV = f"Apple Development: maintainer@example.invalid ({OTHER_TEAM})"
# The name of an Apple Development identity ends in the developer's ID, which says nothing about the team.
APPLE_DEV_ENDING_IN_TEAM = f"Apple Development: maintainer@example.invalid ({TEAM})"
TEAM_NOT_AT_END = f"Developer ID Application: Example ({TEAM}) Other Company ({OTHER_TEAM})"
TEAM_WITHOUT_SPACE = f"Developer ID Application: Example Other Company X({TEAM})"
QUOTED_PROJECT_DEVID = f'Developer ID Application: Example "Quoted" Maintainer ({TEAM})'


class FakeTools:
    """A bin directory with a fake `security` that lists the given identities and a fake `codesign`, both logging
    their arguments."""

    def __init__(self, base: Path):
        self.bin = base / "bin"
        self.bin.mkdir(parents=True)
        self.security_log = base / "security.log"
        self.codesign_log = base / "codesign.log"
        self.listing = base / "identities"
        self._write("security", f'echo "$*" >> "{self.security_log}"\ncat "{self.listing}"\n')
        self._write("codesign", f'printf "%s\\n" "$*" >> "{self.codesign_log}"\n')
        self._write("zstd", 'cat > "${@: -1}"\n')
        self.identities([])

    def _write(self, name: str, body: str) -> None:
        path = self.bin / name
        path.write_text("#!/bin/bash\n" + body, encoding="utf-8")
        path.chmod(0o755)

    def identities(self, names: list[str]) -> list[str]:
        """List `names` as `security find-identity -v` does; returns their SHA-1s, which are all different."""
        hashes = [f"{0xC0DE51600000 + n:040X}" for n in range(1, len(names) + 1)]
        lines = [f'  {n}) {h} "{name}"' for n, (h, name) in enumerate(zip(hashes, names), 1)]
        lines.append(f"     {len(names)} valid identities found")
        self.listing.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return hashes

    def security_calls(self) -> str:
        return self.security_log.read_text(encoding="utf-8") if self.security_log.exists() else ""

    def codesign_calls(self) -> str:
        return self.codesign_log.read_text(encoding="utf-8") if self.codesign_log.exists() else ""


class TempCase(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name)
        self.fakes = FakeTools(self.tmp)


class HelperTests(TempCase):
    """scripts/codesign_identity.sh on its own."""

    def choose(self, *, repo_root: Path = ROOT, env_id: str | None = None) -> subprocess.CompletedProcess:
        env = {k: v for k, v in os.environ.items() if k != "OPD_CODESIGN_ID"}
        env["PATH"] = f"{self.fakes.bin}{os.pathsep}{env.get('PATH', '')}"
        if env_id is not None:
            env["OPD_CODESIGN_ID"] = env_id
        return subprocess.run(
            ["bash", "-c", 'set -euo pipefail; source "$1"; opd_codesign_identity "$2" || exit $?; '
             'printf "%s\\n%s\\n%s\\n" "$SIGN_ID" "$SIGN_NAME" "$SIGN_DESC"', "bash", str(ROOT / HELPER),
             str(repo_root)],
            capture_output=True, text=True, env=env, timeout=30, check=False,
        )

    def assert_refused(self, r: subprocess.CompletedProcess, team: str = TEAM) -> None:
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertEqual(r.stdout, "")
        self.assertIn(f"team {team}", r.stderr)
        self.assertIn("OPD_CODESIGN_ID", r.stderr)

    def test_project_team_developer_id_wins_over_earlier_identities(self):
        hashes = self.fakes.identities([OTHER_DEVID, OTHER_APPLE_DEV, APPLE_DEV_ENDING_IN_TEAM, PROJECT_DEVID])
        r = self.choose()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), [hashes[3], PROJECT_DEVID, PROJECT_DEVID])

    def test_sha1_of_the_first_of_two_identities_with_one_name(self):
        """A renewed certificate has the same name as the old one; codesign --sign <name> would be ambiguous."""
        hashes = self.fakes.identities([OTHER_DEVID, PROJECT_DEVID, PROJECT_DEVID])
        r = self.choose()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines()[:2], [hashes[1], PROJECT_DEVID])

    def test_name_with_quotes(self):
        hashes = self.fakes.identities([OTHER_DEVID, QUOTED_PROJECT_DEVID])
        r = self.choose()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines()[:2], [hashes[1], QUOTED_PROJECT_DEVID])

    def test_other_teams_and_apple_development_are_refused(self):
        self.fakes.identities([OTHER_DEVID, OTHER_APPLE_DEV, APPLE_DEV_ENDING_IN_TEAM, TEAM_NOT_AT_END,
                               TEAM_WITHOUT_SPACE])
        self.assert_refused(self.choose())

    def test_empty_keychain_and_failing_security_are_refused(self):
        self.assert_refused(self.choose())
        (self.fakes.bin / "security").write_text("#!/bin/bash\nexit 1\n", encoding="utf-8")
        self.assert_refused(self.choose())

    def test_opd_codesign_id_is_used_as_given_without_asking_the_keychain(self):
        self.fakes.identities([PROJECT_DEVID])
        for given in ("-", OTHER_DEVID, "0123456789ABCDEF0123456789ABCDEF01234567"):
            with self.subTest(given=given):
                r = self.choose(env_id=given)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.splitlines(), [given, given, "OPD_CODESIGN_ID"])
        self.assertEqual(self.fakes.security_calls(), "")

    def tree(self, core: str | None) -> Path:
        repo = Path(tempfile.mkdtemp(dir=self.tmp, prefix="repo-"))
        if core is not None:
            (repo / UPDATER_CORE).parent.mkdir(parents=True)
            (repo / UPDATER_CORE).write_text(core, encoding="utf-8")
        return repo

    def test_expected_team_declaration_forms(self):
        other = "Developer ID Application: Example Other Company (ZZZZZZZZZ2)"
        hashes = self.fakes.identities([other, PROJECT_DEVID])
        forms = {
            "plain": f'    public static let expectedTeamID = "{TEAM}"\n',
            "type annotation": f'public  static  let  expectedTeamID :  String  =  "{TEAM}"  // team\n',
            "commented lines and similar names": (
                '// public static let expectedTeamID = "ZZZZZZZZZ2"\n'
                '    //static let expectedTeamID = "ZZZZZZZZZ2"\n'
                '    static let legacyExpectedTeamID = "ZZZZZZZZZ2"\n'
                '    let note = "expectedTeamID = \\"ZZZZZZZZZ2\\""\n'
                f'    static let expectedTeamID: String = "{TEAM}"\n'),
        }
        for form, core in forms.items():
            with self.subTest(form=form):
                r = self.choose(repo_root=self.tree(core))
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.splitlines()[0], hashes[1])

    def test_unreadable_expected_team_is_refused(self):
        self.fakes.identities([OTHER_DEVID, PROJECT_DEVID])
        cores = {
            "missing file": None,
            "no declaration": "public enum OPDUpdaterConstants {}\n",
            "only commented": f'// public static let expectedTeamID = "{TEAM}"\n',
            "computed": "public static let expectedTeamID = teamFromBuild()\n",
            "two teams": f'static let expectedTeamID = "{TEAM}"\nstatic let expectedTeamID = "{OTHER_TEAM}"\n',
        }
        for case, core in cores.items():
            with self.subTest(case=case):
                r = self.choose(repo_root=self.tree(core))
                self.assertNotEqual(r.returncode, 0, r.stdout)
                self.assertEqual(r.stdout, "")
                self.assertIn("expectedTeamID", r.stderr)
                self.assertIn("OPD_CODESIGN_ID", r.stderr)


class BuildScriptTests(TempCase):
    """Each signing script, run in a scratch tree until its first build step."""

    def setUp(self):
        super().setUp()
        self.text_bin = self.tmp / "text-bin"
        self.text_bin.mkdir()
        for tool in TEXT_TOOLS:
            found = shutil.which(tool)
            self.assertIsNotNone(found, tool)
            (self.text_bin / tool).symlink_to(found)

    def run_script(self, rel: str, env_id: str | None = None) -> subprocess.CompletedProcess:
        repo = Path(tempfile.mkdtemp(dir=self.tmp, prefix="repo-"))
        for name in (rel, HELPER, UPDATER_CORE):
            if (ROOT / name).is_file():
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(ROOT / name, repo / name)
        (repo / "home").mkdir()
        args = [a.replace("{out}", str(repo / "out")) for a in SIGNING_SCRIPTS[rel]]
        env = {"PATH": f"{self.fakes.bin}{os.pathsep}{self.text_bin}", "HOME": str(repo / "home"),
               "TMPDIR": str(repo / "home"), "LC_ALL": "C"}
        if env_id is not None:
            env["OPD_CODESIGN_ID"] = env_id
        return subprocess.run([str(self.text_bin / "bash"), str(repo / rel), *args], cwd=repo, env=env,
                              capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
                              check=False)

    def test_scripts_sign_with_the_project_team_listed_after_another(self):
        hashes = self.fakes.identities([OTHER_DEVID, OTHER_APPLE_DEV, APPLE_DEV_ENDING_IN_TEAM, PROJECT_DEVID])
        for rel in SIGNING_SCRIPTS:
            with self.subTest(script=rel):
                r = self.run_script(rel)
                self.assertIn(f"Signing with: {hashes[3]} ({PROJECT_DEVID})", r.stdout, r.stdout + r.stderr)
                self.assertNotIn(OTHER_TEAM, r.stdout + self.fakes.codesign_calls())

    def test_scripts_stop_before_building_without_a_project_team_identity(self):
        self.fakes.identities([OTHER_DEVID, OTHER_APPLE_DEV, APPLE_DEV_ENDING_IN_TEAM])
        for rel in SIGNING_SCRIPTS:
            with self.subTest(script=rel):
                r = self.run_script(rel)
                self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                self.assertNotIn("Signing with:", r.stdout)
                self.assertIn(f"team {TEAM}", r.stderr)
                self.assertIn("OPD_CODESIGN_ID", r.stderr)
                self.assertNotIn("command not found", r.stderr, "the script went past the identity check")
        self.assertEqual(self.fakes.codesign_calls(), "")

    def test_scripts_take_opd_codesign_id_as_given(self):
        self.fakes.identities([PROJECT_DEVID])
        for given in ("-", OTHER_DEVID):
            for rel in SIGNING_SCRIPTS:
                with self.subTest(script=rel, given=given):
                    r = self.run_script(rel, env_id=given)
                    self.assertIn(f"Signing with: {given}", r.stdout, r.stdout + r.stderr)
        self.assertEqual(self.fakes.security_calls(), "")

    def test_only_the_helper_reads_the_keychain(self):
        readers = sorted(
            str(p.relative_to(ROOT)) for top in ("scripts", "tools", "board")
            for p in (ROOT / top).rglob("*") if p.suffix in (".sh", ".py") and p.is_file()
            and "find-identity" in p.read_text(encoding="utf-8", errors="replace")
        )
        self.assertEqual(readers, [HELPER])


class CompanionFreshnessTests(TempCase):
    """`companion_freshness.py sync --if-developer-id` repacks only when package_companions.sh can sign."""

    def setUp(self):
        super().setUp()
        self.repo = self.tmp / "repo"
        for name in (HELPER, UPDATER_CORE):
            if (ROOT / name).is_file():
                (self.repo / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(ROOT / name, self.repo / name)
        self.pack_log = self.repo / "pack.log"
        (self.repo / "scripts").mkdir(parents=True, exist_ok=True)
        (self.repo / "scripts/package_companions.sh").write_text(f'echo "$*" >> "{self.pack_log}"\n', encoding="utf-8")

    def sync(self, env_id: str | None = None) -> bool:
        """Run the sync with one stale kit; True when it called package_companions.sh."""
        env = {k: v for k, v in os.environ.items() if k not in ("OPD_CODESIGN_ID", "OPD_AUTO_SYNC_COMPANIONS")}
        env["PATH"] = f"{self.fakes.bin}{os.pathsep}{env.get('PATH', '')}"
        if env_id is not None:
            env["OPD_CODESIGN_ID"] = env_id
        stale = [cf.KitStatus(kit="hwcheck", archive_rel="companion/opd-hw-check.tar.zst", stale=True, reason="test")]
        self.pack_log.unlink(missing_ok=True)
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(cf, "check_companions", return_value=stale), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cf.sync_companions(self.repo, if_developer_id=True), 0)
        return self.pack_log.exists()

    def test_repacks_with_the_project_team_identity(self):
        self.fakes.identities([OTHER_DEVID, PROJECT_DEVID])
        self.assertTrue(self.sync())

    def test_skips_with_only_another_team(self):
        self.fakes.identities([OTHER_DEVID, OTHER_APPLE_DEV, APPLE_DEV_ENDING_IN_TEAM])
        self.assertFalse(self.sync())

    def test_opd_codesign_id(self):
        self.fakes.identities([PROJECT_DEVID])
        self.assertTrue(self.sync(env_id=OTHER_DEVID))
        self.assertTrue(self.sync(env_id="0123456789ABCDEF0123456789ABCDEF01234567"))
        self.assertFalse(self.sync(env_id="-"))
        self.assertEqual(self.fakes.security_calls(), "")


if __name__ == "__main__":
    unittest.main()
