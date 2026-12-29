#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds and signs OPDKeyboard.app and OPDFocusHelper.app and stages them with the LaunchAgent and
# the install scripts.
# Usage: build_and_install.sh [output directory]. Copy the output to the tablet and run
# `sudo ./install.sh` there.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDKeyboard}"
APP="$OUT_DIR/OPDKeyboard.app"
HELPER_DIR="$SCRIPT_DIR/../OPDFocusHelper"
HELPER="$OUT_DIR/OPDFocusHelper.app"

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

rm -rf "$APP" "$HELPER"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$HELPER/Contents/MacOS"

echo "==> [1/4] Compiling the HID device..."
clang++ -target "$TARGET" -isysroot "$SDK" -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$REPO_ROOT/board/opd2515/package" \
  -c "$SCRIPT_DIR/OPDKeyboardHIDDevice.mm" -o "$OUT_DIR/OPDKeyboardHIDDevice.o"

echo "==> [2/4] Compiling the keyboard app..."
# WindowServer refuses connections before login unless the executable has a __CGPreLoginApp,__cgpreloginapp section.
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" -O \
  -import-objc-header "$SCRIPT_DIR/OPDKeyboardHIDDevice.h" \
  "$REPO_ROOT/tools/tablet/OPDTouchControl/OPDL10n.swift" \
  "$SCRIPT_DIR"/*.swift "$REPO_ROOT/tools/tablet/OPDTouchControl/OPDInteractionCore.swift" \
  "$OUT_DIR/OPDKeyboardHIDDevice.o" \
  -framework AppKit -framework SwiftUI -framework Combine -framework QuartzCore \
  -framework IOKit -framework CoreFoundation -framework Carbon \
  -framework ApplicationServices -framework AVFoundation \
  -Xlinker -lc++ \
  -Xlinker -sectcreate -Xlinker __CGPreLoginApp -Xlinker __cgpreloginapp -Xlinker /dev/null \
  -o "$APP/Contents/MacOS/OPDKeyboard"

for app_lang in zh-Hans en; do
  app_lproj="$APP/Contents/Resources/$app_lang.lproj"
  mkdir -p "$app_lproj"
  cp "$SCRIPT_DIR/Resources/$app_lang.lproj/InfoPlist.strings" "$app_lproj/"
done

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh-Hans</string>
    <key>CFBundleLocalizations</key>
    <array>
        <string>zh-Hans</string>
        <string>en</string>
    </array>
    <key>CFBundleExecutable</key>
    <string>OPDKeyboard</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDKeyboard</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPPO Pad 键盘</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>MacOSX</string>
    </array>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST
cp "$REPO_ROOT/tools/tablet/OPDTouchControl/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
cp "$SCRIPT_DIR/org.unixnu.opd-keyboard.plist" "$SCRIPT_DIR/install.sh" "$SCRIPT_DIR/uninstall.sh" "$OUT_DIR/"

echo "==> [3/4] Compiling the focus helper..."
swiftc -target "$TARGET" -sdk "$SDK" -O \
  "$HELPER_DIR/main.swift" "$SCRIPT_DIR/OPDTextSession.swift" \
  -framework Cocoa -framework InputMethodKit \
  -o "$HELPER/Contents/MacOS/OPDFocusHelper"
cp "$HELPER_DIR/Info.plist" "$HELPER/Contents/Info.plist"

echo "==> [4/4] Signing..."
# A stable identity keeps the Accessibility grant across rebuilds.
for bundle in "$HELPER" "$APP"; do
  codesign --force --sign "$SIGN_ID" "$bundle"
  codesign --verify --strict "$bundle"
done

echo "PASS: Built $HELPER and $APP ($(du -sh "$APP" | awk '{print $1}'))"
