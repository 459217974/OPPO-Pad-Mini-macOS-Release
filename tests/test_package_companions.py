#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side release packaging tests with synthetic kit build commands."""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = (
    "LICENSE", "THIRD_PARTY_NOTICES.md", "efi/LICENSE", "efi/UniXNU.efi",
    "efi/DarwinBoot.efi", "efi/unixnu.toml.template",
    "companion/OPDTouchControl.app.tar.zst", "companion/OPDCamera-kit.tar.zst",
    "companion/OPDUnlock-kit.tar.zst", "companion/opd-hw-check.tar.zst",
    "companion/OPDPenBridge-kit.tar.zst",
)
TOUCH = FILES[6]
UNLOCK = FILES[8]


class CompanionPackagingTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.repo = Path(temp.name)
        self.releases = self.repo / "releases"
        for rel in ("scripts/package_companions.sh", "scripts/codesign_identity.sh"):
            if (ROOT / rel).is_file():
                self.write(rel, (ROOT / rel).read_text(encoding="utf-8"))
        self.write("bin/zstd", '#!/usr/bin/env bash\ncat > "${@: -1}"\n', executable=True)
        self.write("bin/security", '#!/usr/bin/env bash\n'
                   f'echo \'  1) {"A" * 40} "Developer ID Application: Employer (AAAAAAAAAA)"\'\n'
                   f'echo \'  2) {"B" * 40} "Developer ID Application: Owner (BBBBBBBBBB)"\'\n', executable=True)
        self.write("tools/tablet/OPDUpdater/OPDUpdaterCore.swift", 'static let expectedTeamID = "BBBBBBBBBB"\n')
        self.write("tools/tablet/OPDTouchControl/build_and_install.sh",
                   'mkdir -p "$1/OPDTouchControl.app"\nprintf "fresh app" > "$1/OPDTouchControl.app/fixture"\n')
        self.write("tools/tablet/OPDUnlock/build_and_install.sh",
                   'if [[ "${FAIL_UNLOCK:-}" == 1 ]]; then exit 9; fi\n'
                   'mkdir -p "$1/OPDUnlockPlugin.bundle"\ntouch "$1/opd-unlockd" "$1/opd-unlock-ctl" "$1/opd-exit"\n')
        for name in ("org.unixnu.opd-unlockd.plist", "org.unixnu.opd-exit.plist", "restore_authdb.sh", "install.sh"):
            self.write(f"tools/tablet/OPDUnlock/{name}", "fixture\n")
        for name in FILES:
            self.write(f"releases/{name}", f"previous {name}\n")
        self.write("releases/SHA256SUMS.txt", self.expected_sums())

    def write(self, name, content, executable=False):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8", newline="\n")
        if executable:
            path.chmod(0o755)

    def expected_sums(self):
        return "".join(f"{hashlib.sha256((self.releases / rel).read_bytes()).hexdigest()}  {rel}\n" for rel in FILES)

    def pack(self, *, fail_unlock=False, only="touchcontrol,unlock"):
        return subprocess.run(
            ["bash", "-c", f'export PATH="$PWD/bin:$PATH"; exec bash scripts/package_companions.sh --only {only}'],
            cwd=self.repo, env={**{k: v for k, v in os.environ.items() if k != "OPD_CODESIGN_ID"}, "FAIL_UNLOCK": "1" if fail_unlock else ""},
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
        )

    def snapshot(self):
        return {name: (self.releases / name).read_bytes() for name in (*FILES, "SHA256SUMS.txt")
                if (self.releases / name).is_file()}

    def test_kits_are_signed_by_the_team_the_updater_accepts(self):
        result = self.pack()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"Signing with: {'B' * 40} (Developer ID Application: Owner (BBBBBBBBBB))", result.stdout)

    def test_failed_later_build_preserves_all_published_files(self):
        before = self.snapshot()
        result = self.pack(fail_unlock=True)
        self.assertEqual(result.returncode, 9, result.stdout + result.stderr)
        self.assertEqual(self.snapshot(), before)

    def test_failed_checksum_preserves_preexisting_publication(self):
        (self.releases / "efi/LICENSE").unlink()
        before = self.snapshot()
        result = self.pack()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.snapshot(), before)

    def test_success_replaces_only_selected_kits_and_updates_checksums(self):
        before = self.snapshot()
        result = self.pack()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        after = self.snapshot()
        for name in FILES:
            if name in (TOUCH, UNLOCK):
                self.assertNotEqual(after[name], before[name])
            else:
                self.assertEqual(after[name], before[name])
        with tarfile.open(self.releases / TOUCH) as tf:
            self.assertIn("OPDTouchControl.app/fixture", tf.getnames())
        with tarfile.open(self.releases / UNLOCK) as tf:
            self.assertTrue({"install.sh", "OPDUnlockPlugin.bundle", "opd-exit", "org.unixnu.opd-exit.plist"} <= set(tf.getnames()))
        checksums = {
            line[66:]: line[:64] for line in after["SHA256SUMS.txt"].decode().splitlines()
            if not line.startswith("#")
        }
        self.assertEqual(checksums, {name: hashlib.sha256(after[name]).hexdigest() for name in FILES})
        self.assertEqual(list(self.releases.glob(".opd-companions.*")), [])

    def test_hw_check_is_signed_with_the_team_listed_second(self):
        """opd-hw-check, which package_companions.sh signs itself, gets the identity of the team in expectedTeamID
        although `security` lists another team's Developer ID first."""
        signed = self.repo / "codesign.log"
        self.write("bin/codesign", f'#!/usr/bin/env bash\nprintf "%s\\n" "$3" >> "{signed}"\n', executable=True)
        self.write("bin/xcrun", "#!/usr/bin/env bash\necho /nonexistent-sdk\n", executable=True)
        self.write("bin/clang", '#!/usr/bin/env bash\nwhile [[ $# -gt 0 ]]; do [[ "$1" == -o ]] && : > "$2"; shift; done\n',
                   executable=True)
        self.write("tools/tablet/opd-hw-check.c", "int main(void) { return 0; }\n")
        result = self.pack(only="hwcheck")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(signed.read_text(encoding="utf-8").splitlines(), ["B" * 40])

    def test_no_identity_of_the_team_stops_before_any_build(self):
        """With only another team's Developer ID, nothing is built or signed and the published files stay as they were."""
        self.write("bin/security", '#!/usr/bin/env bash\n'
                   f'echo \'  1) {"A" * 40} "Developer ID Application: Employer (AAAAAAAAAA)"\'\n', executable=True)
        before = self.snapshot()
        result = self.pack()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("team BBBBBBBBBB", result.stderr)
        self.assertIn("OPD_CODESIGN_ID", result.stderr)
        self.assertNotIn("Signing with:", result.stdout)
        self.assertNotIn("Building", result.stdout)
        self.assertEqual(self.snapshot(), before)


if __name__ == "__main__":
    unittest.main()
