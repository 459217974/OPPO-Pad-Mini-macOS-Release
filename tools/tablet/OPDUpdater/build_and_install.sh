#!/bin/bash
# Build & sign standalone `opd-updater` (CLI + root LaunchDaemon `opd-updaterd`) for OPD2515.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDUpdater}"
BIN="$OUT_DIR/opd-updater"
PLIST_OUT="$OUT_DIR/org.unixnu.opd-updaterd.plist"

# Signing identity: OPD_CODESIGN_ID, otherwise the Developer ID Application of this tree's team
# (scripts/codesign_identity.sh). It is chosen before building, so a host without one stops here.
# shellcheck source=../../../scripts/codesign_identity.sh
source "$REPO_ROOT/scripts/codesign_identity.sh"
opd_codesign_identity "$REPO_ROOT" || exit 1
echo "==> Signing with: $SIGN_ID ($SIGN_DESC)"

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TARGET="arm64-apple-macos26.0"

mkdir -p "$OUT_DIR"

echo "==> [1/2] Compiling opd-updater (CLI + opd-updaterd daemon)..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" -O \
  "$REPO_ROOT/tools/tablet/OPDTouchControl/OPDL10n.swift" \
  "$SCRIPT_DIR/OPDUpdaterCore.swift" \
  "$SCRIPT_DIR/OPDUpdaterSystem.swift" \
  "$SCRIPT_DIR/main.swift" \
  -framework Foundation -framework CryptoKit -framework IOKit -framework Security \
  -o "$BIN"

cp "$SCRIPT_DIR/org.unixnu.opd-updaterd.plist" "$PLIST_OUT"

echo "==> [2/2] Signing opd-updater..."
codesign --force --sign "$SIGN_ID" "$BIN"

echo "PASS: Built $BIN ($(du -sh "$BIN" | awk '{print $1}'))"
