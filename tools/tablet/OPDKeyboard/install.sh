#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Installs OPDKeyboard on the tablet: sudo ./install.sh
# Expects OPDKeyboard.app, OPDFocusHelper.app and org.unixnu.opd-keyboard.plist next to this script.
set -euo pipefail

SRC="$(cd "$(dirname "$0")" && pwd)"
LABEL="org.unixnu.opd-keyboard"
DEST="/Library/Application Support/org.unixnu.OPDKeyboard"
AGENT="/Library/LaunchAgents/$LABEL.plist"
HELPER="/Library/Input Methods/OPDFocusHelper.app"
CONTROL="/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl"

[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 1; }
codesign --verify --strict "$SRC/OPDKeyboard.app"
codesign --verify --strict "$SRC/OPDFocusHelper.app"
plutil -lint -s "$SRC/$LABEL.plist"

# An OPDTouchControl without the handover would draw a second keyboard.
if [ -e "$CONTROL" ] && ! grep -q "org.unixnu.opdkbd.YieldRequest" "$CONTROL"; then
  echo "ERROR: update OPDTouchControl first; the installed version cannot hand the keyboard over" >&2
  exit 1
fi

mkdir -p "$DEST"
rm -rf "$DEST/OPDKeyboard.new"
ditto "$SRC/OPDKeyboard.app" "$DEST/OPDKeyboard.new"
cp "$SRC/uninstall.sh" "$DEST/uninstall.sh"
chown -R root:wheel "$DEST"
chmod -R u=rwX,go=rX "$DEST"
chmod 755 "$DEST/uninstall.sh"

# With nobody logged in, the agent starts at the next login window or login.
UID_ON_SCREEN="$(stat -f %u /dev/console)"
if [ "$UID_ON_SCREEN" -ge 500 ]; then
  launchctl bootout "gui/$UID_ON_SCREEN/$LABEL" 2>/dev/null || true
fi
rm -rf "$DEST/OPDKeyboard.app"
mv "$DEST/OPDKeyboard.new" "$DEST/OPDKeyboard.app"
install -o root -g wheel -m 644 "$SRC/$LABEL.plist" "$AGENT"

# Installed but not switched on: the keyboard settings register it when the user asks for it.
# It is staged outside the folder, where macOS would take the copy for a second input method.
mkdir -p "$(dirname "$HELPER")"
rm -rf "$DEST/OPDFocusHelper.new" "$HELPER"
ditto "$SRC/OPDFocusHelper.app" "$DEST/OPDFocusHelper.new"
chown -R root:wheel "$DEST/OPDFocusHelper.new"
chmod -R u=rwX,go=rX "$DEST/OPDFocusHelper.new"
mv "$DEST/OPDFocusHelper.new" "$HELPER"

if [ "$UID_ON_SCREEN" -ge 500 ]; then
  # launchd refuses the label until the previous instance has exited.
  for attempt in 1 2 3 4 5; do
    launchctl bootstrap "gui/$UID_ON_SCREEN" "$AGENT" 2>/dev/null && break
    [ "$attempt" = 5 ] && { echo "ERROR: launchd did not accept $AGENT; log out and in again" >&2; exit 1; }
    sleep 1
  done
fi
echo "Installed. To go back to the keyboard in OPDTouchControl: sudo \"$DEST/uninstall.sh\""
