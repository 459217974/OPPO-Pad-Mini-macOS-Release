#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""install.sh of OPDUnlock: the background service is always installed, the PIN lock screen only on request."""
from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "tools/tablet/OPDUnlock"
BASE = "Library/Application Support/org.unixnu.OPDUnlock"
LIVE = "Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle"
BINARY = "Contents/MacOS/OPDUnlockPlugin"

# Stands in for opd-unlock-ctl: logs the command, and puts the packaged plugin in place for install-plugin.
CTL = f"""#!/bin/bash
root="$OPD_INSTALL_ROOT"
echo "$1" >> "$root/ctl.log"
[ "$1" = "${{CTL_FAILS:-}}" ] && exit 1
if [ "$1" = install-plugin ]; then
  rm -rf "$root/{LIVE}"
  mkdir -p "$(dirname "$root/{LIVE}")"
  cp -R "$root/{BASE}/plugin/OPDUnlockPlugin.bundle" "$root/{LIVE}"
fi
exit 0
"""


class UnlockInstallTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.kit, self.root = Path(temp.name, "kit"), Path(temp.name, "root")
        self.root.mkdir()
        self.write(self.kit / "OPDUnlockPlugin.bundle" / BINARY, "new plugin")
        self.write(self.kit / "opd-unlockd", "new service")
        self.write(self.kit / "opd-unlock-ctl", CTL)
        for name in ("install.sh", "restore_authdb.sh", "org.unixnu.opd-unlockd.plist"):
            self.write(self.kit / name, (SRC / name).read_text(encoding="utf-8"))

    @staticmethod
    def write(path: Path, text: str):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def install(self, *args, **env):
        return subprocess.run(
            ["bash", str(self.kit / "install.sh"), *args],
            env={**os.environ, "OPD_INSTALL_ROOT": str(self.root), **env},
            capture_output=True, text=True, timeout=30,
        )

    def text(self, relative: str) -> str:
        return (self.root / relative).read_text(encoding="utf-8")

    def commands(self) -> list[str]:
        return self.text("ctl.log").split()

    def test_the_pin_lock_screen_is_not_installed_by_default(self):
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.root / LIVE).exists())
        self.assertNotIn("install-plugin", self.commands())
        self.assertIn("lock screen not installed", result.stdout)
        # The service and the plugin the control center can install later.
        self.assertEqual(self.text(f"{BASE}/opd-unlockd"), "new service")
        self.assertEqual(self.text(f"{BASE}/plugin/OPDUnlockPlugin.bundle/{BINARY}"), "new plugin")
        self.assertTrue((self.root / "Library/LaunchDaemons/org.unixnu.opd-unlockd.plist").is_file())

    def test_with_pin_installs_it(self):
        self.assertEqual(self.install("--with-pin").returncode, 0)
        self.assertEqual(self.text(f"{LIVE}/{BINARY}"), "new plugin")

    def test_an_update_keeps_an_installed_pin_lock_screen(self):
        self.write(self.root / LIVE / BINARY, "old plugin")
        self.assertEqual(self.install().returncode, 0)
        self.assertEqual(self.text(f"{LIVE}/{BINARY}"), "new plugin")
        self.assertTrue(set(self.commands()) <= {"install-plugin", "confirm-control-center"})

    def test_a_failed_plugin_update_is_reported_and_leaves_the_old_one(self):
        self.write(self.root / LIVE / BINARY, "old plugin")
        self.assertNotEqual(self.install(CTL_FAILS="install-plugin").returncode, 0)
        self.assertIn("confirm-control-center", self.commands())  # the service is still set up
        self.assertEqual(self.text(f"{LIVE}/{BINARY}"), "old plugin")

    def test_an_unconfirmed_control_center_does_not_stop_the_installation(self):
        self.assertEqual(self.install(CTL_FAILS="confirm-control-center").returncode, 0)

    def test_an_incomplete_kit_changes_nothing(self):
        (self.kit / "opd-unlockd").unlink()
        self.assertNotEqual(self.install().returncode, 0)
        self.assertEqual(list(self.root.iterdir()), [])

    def test_repeating_the_installation_works(self):
        for _ in range(2):
            self.assertEqual(self.install().returncode, 0)
        self.assertEqual(self.text(f"{BASE}/plugin/OPDUnlockPlugin.bundle/{BINARY}"), "new plugin")


if __name__ == "__main__":
    unittest.main()
