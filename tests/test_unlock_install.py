#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""install.sh of OPDUnlock: the background service is always installed, the PIN lock screen and
opd-exit only on request."""
from __future__ import annotations

import os
import plistlib
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "tools/tablet/OPDUnlock"
BASE = "Library/Application Support/org.unixnu.OPDUnlock"
LIVE = "Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle"
EXIT_PLIST = "Library/LaunchDaemons/org.unixnu.opd-exit.plist"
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


# Stands in for launchctl: like launchd, it reads the plist only in bootstrap and refuses a job that is still loaded.
LAUNCHCTL = """#!/bin/bash
root="$OPD_INSTALL_ROOT"
echo "$*" >> "$root/launchctl.log"
case "$1" in
  bootout) echo 2 > "$root/ending" ;;
  bootstrap)
    left="$(cat "$root/ending" 2>/dev/null || echo 0)"
    [ "$left" -gt 0 ] && { echo $((left - 1)) > "$root/ending"; exit 37; }
    cp "$3" "$root/loaded-$(basename "$3")" ;;
esac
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
        self.write(self.kit / "opd-exit", "new exit")
        self.write(self.kit / "opd-unlock-ctl", CTL)
        for name in ("install.sh", "restore_authdb.sh", "org.unixnu.opd-unlockd.plist", "org.unixnu.opd-exit.plist"):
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

    def install_and_start(self, *args):
        for name, text in (("launchctl", LAUNCHCTL), ("pgrep", "#!/bin/bash\nexit 0\n")):
            self.write(self.kit / "bin" / name, text)
            (self.kit / "bin" / name).chmod(0o755)
        path = f"{self.kit / 'bin'}:{os.environ['PATH']}"
        result = self.install(*args, OPD_INSTALL_START="1", PATH=path)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_an_update_makes_launchd_read_the_new_plist(self):
        self.write(self.root / "loaded-org.unixnu.opd-unlockd.plist", "old")
        self.install_and_start()
        self.assertNotIn("opd-exit", self.text("launchctl.log"))
        with (self.root / "loaded-org.unixnu.opd-unlockd.plist").open("rb") as f:
            loaded = plistlib.load(f)
        header = (SRC / "OPDUnlockXpc.h").read_text(encoding="utf-8")
        service = re.search(r'kMachService = "([^"]+)"', header).group(1)
        self.assertEqual(loaded["MachServices"], {service: True})

    def test_opd_exit_is_not_installed_by_default(self):
        self.assertEqual(self.install().returncode, 0)
        self.assertFalse((self.root / EXIT_PLIST).exists())
        self.assertFalse((self.root / BASE / "opd-exit").exists())

    def test_opd_exit_is_installed_updated_and_removed(self):
        self.install_and_start("--with-fast-exit")
        with (self.root / "loaded-org.unixnu.opd-exit.plist").open("rb") as f:
            program = plistlib.load(f)["ProgramArguments"]
        self.assertEqual(program, [f"/{BASE}/opd-exit"])
        self.assertEqual(self.text(f"{BASE}/opd-exit"), "new exit")

        self.write(self.kit / "opd-exit", "newer exit")
        self.assertEqual(self.install().returncode, 0)
        self.assertEqual(self.text(f"{BASE}/opd-exit"), "newer exit")

        (self.root / "launchctl.log").unlink()
        self.install_and_start("--remove-fast-exit")
        self.assertEqual(self.text("launchctl.log").split(), ["bootout", "system/org.unixnu.opd-exit"])
        self.assertFalse((self.root / EXIT_PLIST).exists())
        self.assertFalse((self.root / BASE / "opd-exit").exists())
        self.assertEqual(self.text(f"{BASE}/opd-unlockd"), "new service")

        self.assertEqual(self.install("--remove-fast-exit").returncode, 0)  # nothing left to remove

    def test_every_reason_has_a_text_in_the_control_center(self):
        code = "".join((SRC / n).read_text(encoding="utf-8") for n in ("OPDPluginSetup.h", "OPDUnlockSystem.h"))
        reasons = set(re.findall(r'"([a-z_]+): ', code)) - {"code"}
        panel = (ROOT / "tools/tablet/OPDTouchControl/OPDPanelCore.swift").read_text(encoding="utf-8")
        body = panel.split("func opdUnlockReasonText", 1)[1].split("\n}", 1)[0]
        self.assertGreater(len(reasons), 10)
        self.assertEqual(reasons, set(re.findall(r'case "([a-z_]+)"', body)))

    def test_repeating_the_installation_works(self):
        for _ in range(2):
            self.assertEqual(self.install().returncode, 0)
        self.assertEqual(self.text(f"{BASE}/plugin/OPDUnlockPlugin.bundle/{BINARY}"), "new plugin")


if __name__ == "__main__":
    unittest.main()
