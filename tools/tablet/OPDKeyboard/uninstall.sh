#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Removes OPDKeyboard from the tablet. A running OPDTouchControl takes the keyboard over at once.
set -euo pipefail

LABEL="org.unixnu.opd-keyboard"
[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 1; }

rm -f "/Library/LaunchAgents/$LABEL.plist"
UID_ON_SCREEN="$(stat -f %u /dev/console)"
if [ "$UID_ON_SCREEN" -ge 500 ]; then
  launchctl bootout "gui/$UID_ON_SCREEN/$LABEL" 2>/dev/null || true
fi
rm -rf "/Library/Application Support/org.unixnu.OPDKeyboard" "/Library/Input Methods/OPDFocusHelper.app"
echo "Removed OPDKeyboard. A focus helper that was switched on runs until the next login."
