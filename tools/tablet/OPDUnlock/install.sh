#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install or update OPDUnlock on the tablet, from the folder that holds this script and the built files.
#
#   sudo bash install.sh              the background service opd-unlockd, which every tablet needs
#   sudo bash install.sh --with-pin   also the PIN and pattern lock screen
#   sudo bash install.sh --with-fast-exit     also opd-exit, which makes shutdown and restart shorter
#   sudo bash install.sh --remove-fast-exit   only remove opd-exit
#
# Without --with-pin the lock screen plugin is only kept next to the service, where macOS does not load it; the control
# center can install and remove it at any time. A plugin that is already installed is updated in either case, and whether
# the PIN lock screen is on stays as it is. An installed opd-exit is updated too.

set -euo pipefail

WITH_PIN=0
FAST_EXIT=0
PLUGIN_FAILED=0
for arg in "$@"; do
  case "$arg" in
    --with-pin) WITH_PIN=1 ;;
    --with-fast-exit) FAST_EXIT=1 ;;
    --remove-fast-exit) FAST_EXIT=-1 ;;
    -h|--help) sed -n '3,13p' "$0"; exit 0 ;;
    *) echo "Unknown option: $arg" >&2; exit 2 ;;
  esac
done

# OPD_INSTALL_ROOT is for tests/test_unlock_install.py: files go below it, and nothing is owned by root. The service is
# then only started with OPD_INSTALL_START, for which the test has its own launchctl and pgrep.
ROOT="${OPD_INSTALL_ROOT:-}"
if [ -z "$ROOT" ] && [ "$(id -u)" -ne 0 ]; then
  echo "FAIL: install.sh must run as root (use sudo)" >&2
  exit 1
fi

KIT="$(cd "$(dirname "$0")" && pwd)"
BASE="$ROOT/Library/Application Support/org.unixnu.OPDUnlock"
LIVE_PLUGIN="$ROOT/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle"
DAEMON_PLIST="$ROOT/Library/LaunchDaemons/org.unixnu.opd-unlockd.plist"
CTL="$ROOT/usr/local/bin/opd-unlock-ctl"
SERVICE="system/org.unixnu.opd-unlockd"
EXIT_PLIST="$ROOT/Library/LaunchDaemons/org.unixnu.opd-exit.plist"
EXIT_SERVICE="system/org.unixnu.opd-exit"
START=0
if [ -z "$ROOT" ] || [ -n "${OPD_INSTALL_START:-}" ]; then START=1; fi

if [ "$FAST_EXIT" -eq -1 ]; then
  [ "$START" -eq 0 ] || launchctl bootout "$EXIT_SERVICE" 2>/dev/null || true
  rm -f "$EXIT_PLIST" "$BASE/opd-exit"
  echo "PASS: opd-exit removed"
  exit 0
fi
[ ! -e "$EXIT_PLIST" ] || FAST_EXIT=1

for item in opd-unlockd opd-unlock-ctl org.unixnu.opd-unlockd.plist restore_authdb.sh opd-exit org.unixnu.opd-exit.plist \
            OPDUnlockPlugin.bundle/Contents/MacOS/OPDUnlockPlugin; do
  [ -f "$KIT/$item" ] || { echo "FAIL: $item is missing from $KIT" >&2; exit 1; }
done

own() { [ -n "$ROOT" ] || chown -R root:wheel "$1"; }

# Files are replaced by a rename, so an interrupted update leaves the old or the new one.
put() {
  cp "$KIT/$1" "$2.new"
  own "$2.new"
  chmod "$3" "$2.new"
  mv -f "$2.new" "$2"
}

mkdir -p "$BASE" "$(dirname "$CTL")" "$(dirname "$DAEMON_PLIST")"
own "$BASE"
chmod 0700 "$BASE"

rm -rf "$BASE/plugin.new"
mkdir "$BASE/plugin.new"
cp -R "$KIT/OPDUnlockPlugin.bundle" "$BASE/plugin.new/"
own "$BASE/plugin.new"
chmod -R go-w "$BASE/plugin.new"
rm -rf "$BASE/plugin"
mv "$BASE/plugin.new" "$BASE/plugin"

put opd-unlock-ctl "$CTL" 0755
put restore_authdb.sh "$BASE/restore_authdb.sh" 0700
put opd-unlockd "$BASE/opd-unlockd" 0700
put org.unixnu.opd-unlockd.plist "$DAEMON_PLIST" 0644

if [ "$WITH_PIN" -eq 1 ] || [ -e "$LIVE_PLUGIN" ]; then
  # The service is needed with or without the plugin, so a failure is only reported at the end.
  "$CTL" install-plugin || PLUGIN_FAILED=1
fi
# A self-built service has to be told which control center it can trust. The control center offers this too.
"$CTL" confirm-control-center || echo "NOTE: confirm the control center later in its touch unlock settings"

# Only loading a job again makes launchd read its plist and start the new program. launchd refuses to load it until the
# old process has ended.
load_job() {
  launchctl enable "$1" 2>/dev/null || true
  launchctl bootout "$1" 2>/dev/null || true
  for _ in $(seq 40); do
    if launchctl bootstrap system "$2" 2>/dev/null; then return 0; fi
    sleep 0.5
  done
  return 1
}

EXIT_FAILED=0
if [ "$FAST_EXIT" -eq 1 ]; then
  put opd-exit "$BASE/opd-exit" 0700
  put org.unixnu.opd-exit.plist "$EXIT_PLIST" 0644
  [ "$START" -eq 0 ] || load_job "$EXIT_SERVICE" "$EXIT_PLIST" || EXIT_FAILED=1
fi

if [ "$START" -eq 1 ]; then
  # The plist names the Mach service the control center talks to.
  load_job "$SERVICE" "$DAEMON_PLIST" ||
    { echo "FAIL: launchd did not load opd-unlockd; it starts at the next boot" >&2; exit 1; }
  sleep 0.6
  pgrep -x opd-unlockd >/dev/null || { echo "FAIL: opd-unlockd did not start" >&2; exit 1; }
fi

if [ "$EXIT_FAILED" -eq 1 ]; then
  echo "NOTE: launchd did not load opd-exit; it starts at the next boot" >&2
fi
if [ "$PLUGIN_FAILED" -eq 1 ]; then
  echo "FAIL: opd-unlockd installed, but the PIN and pattern lock screen was not installed or updated" >&2
  exit 1
elif [ -e "$LIVE_PLUGIN" ]; then
  echo "PASS: opd-unlockd installed, PIN and pattern lock screen installed"
else
  echo "PASS: opd-unlockd installed, PIN and pattern lock screen not installed"
fi
