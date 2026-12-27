#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign & optionally deploy OPDUnlock (OPDUnlockPlugin.bundle + opd-unlockd + opd-unlock-ctl + opd-exit).
#
# Usage:
#   bash tools/tablet/OPDUnlock/build_and_install.sh [--deploy [--with-pin] [--with-fast-exit]] [out_dir]
#
# --deploy runs install.sh on the tablet, which installs the PIN and pattern lock screen only with --with-pin and
# opd-exit only with --with-fast-exit.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
DEPLOY=0
WITH_PIN=""
WITH_EXIT=""
OUT_DIR=""

for arg in "$@"; do
  case "$arg" in
    --deploy) DEPLOY=1 ;;
    --with-pin) WITH_PIN="--with-pin" ;;
    --with-fast-exit) WITH_EXIT="--with-fast-exit" ;;
    *) OUT_DIR="$arg" ;;
  esac
done
[ -z "$OUT_DIR" ] && OUT_DIR="$REPO_ROOT/out/OPDUnlock"

BUNDLE="$OUT_DIR/OPDUnlockPlugin.bundle"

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
TOOLCHAIN="/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain"
PLATFORM_PLUGINS="$(cd "$(dirname "$SDK")/../usr/lib/swift/host/plugins" 2>/dev/null && pwd || true)"
PLUGIN_ARGS=()
if [ -n "$PLATFORM_PLUGINS" ] && [ -d "$PLATFORM_PLUGINS" ] && [ -x "$TOOLCHAIN/usr/bin/swift-plugin-server" ]; then
  PLUGIN_ARGS=(-external-plugin-path "$PLATFORM_PLUGINS#$TOOLCHAIN/usr/bin/swift-plugin-server")
fi

mkdir -p "$OUT_DIR"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

echo "==> [1/4] Compiling opd-unlock-ctl, opd-unlockd & opd-exit..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlock-ctl.mm" \
  -framework Foundation -framework ApplicationServices -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/opd-unlock-ctl"

clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlockd.mm" "$SCRIPT_DIR/OPDDisplayStateRelay.mm" "$SCRIPT_DIR/OPDPowerStateRelay.mm" \
  "$SCRIPT_DIR/OPDScreenLockDelay.mm" "$SCRIPT_DIR/OPDSessionAgents.mm" \
  -framework Foundation -framework OpenDirectory -framework Security -framework IOKit \
  -framework CoreFoundation -framework ApplicationServices -framework SystemConfiguration -framework ServiceManagement -lbsm \
  -o "$OUT_DIR/opd-unlockd"

clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -O2 -Wall -Wextra -Werror \
  "$SCRIPT_DIR/opd-exit.cpp" -o "$OUT_DIR/opd-exit"

echo "==> [2/4] Compiling OPDUnlockPlugin (ObjC++ mechanism + Liquid Glass PIN/Pattern SwiftUI)..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/board/opd2515/package" -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Plugin" \
  -c "$SCRIPT_DIR/Plugin/OPDUnlockMechanism.mm" \
  -o "$OUT_DIR/OPDUnlockMechanism.o"

swiftc -parse-as-library -whole-module-optimization -target arm64-apple-macos26.0 -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -module-name OPDUnlockPlugin \
  -emit-object \
  "$SCRIPT_DIR/Plugin/OPDPatternGridView.swift" \
  "$SCRIPT_DIR/Plugin/OPDPinPadView.swift" \
  -o "$OUT_DIR/OPDUnlockSwiftUI.o"

echo "==> [3/4] Linking OPDUnlockPlugin.bundle..."
swiftc -target arm64-apple-macos26.0 -sdk "$SDK" \
  -Xlinker -bundle \
  "$OUT_DIR/OPDUnlockMechanism.o" "$OUT_DIR/OPDUnlockSwiftUI.o" \
  -framework Cocoa -framework SwiftUI -framework Combine -framework ImageIO \
  -framework Security -framework IOKit -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE/Contents/MacOS/OPDUnlockPlugin"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDUnlockPlugin</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDUnlockPlugin</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDUnlockPlugin</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
</dict>
</plist>
PLIST

echo "==> [4/4] Signing binaries & AuthorizationPlugin bundle..."
echo "    Signing identity: $SIGN_ID"

codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlock-ctl"
codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlockd"
codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-exit"
codesign --force --sign "$SIGN_ID" "$BUNDLE"

echo "PASS: Built OPDUnlockPlugin.bundle ($(du -sh "$BUNDLE" | awk '{print $1}')), opd-unlockd, opd-unlock-ctl, opd-exit"

if [ "$DEPLOY" -eq 1 ]; then
  echo "==> Deploying OPDUnlock suite to tablet over USB-C en1 SSH..."
  python3 - "$REPO_ROOT" "$OUT_DIR" "$SCRIPT_DIR" "$WITH_PIN $WITH_EXIT" <<'PY'
import io, subprocess, sys, tarfile
from pathlib import Path
repo_root, out_dir, script_dir, options = sys.argv[1:5]
sys.path.insert(0, str(Path(repo_root) / "scripts"))
import ui_harness

_, target = ui_harness.discover_en1_ssh_target(wait_sec=10.0)
if not target:
    print("FAIL: tablet en1 IPv6 SSH not found", file=sys.stderr)
    sys.exit(1)
ssh = ui_harness.TabletSsh(target)
try:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        tf.add(f"{out_dir}/OPDUnlockPlugin.bundle", arcname="OPDUnlockPlugin.bundle")
        tf.add(f"{out_dir}/opd-unlockd", arcname="opd-unlockd")
        tf.add(f"{out_dir}/opd-unlock-ctl", arcname="opd-unlock-ctl")
        tf.add(f"{out_dir}/opd-exit", arcname="opd-exit")
        tf.add(f"{script_dir}/org.unixnu.opd-unlockd.plist", arcname="org.unixnu.opd-unlockd.plist")
        tf.add(f"{script_dir}/org.unixnu.opd-exit.plist", arcname="org.unixnu.opd-exit.plist")
        tf.add(f"{script_dir}/restore_authdb.sh", arcname="restore_authdb.sh")
        tf.add(f"{script_dir}/install.sh", arcname="install.sh")
    stage = "/tmp/opd_unlock_stage"
    cmd = (f"rm -rf {stage} && mkdir -p {stage} && tar -xf - -C {stage} && "
           f"echo macos | sudo -S bash {stage}/install.sh {options}; rc=$?; rm -rf {stage}; exit $rc")
    p = subprocess.run(ssh.base_args() + [cmd], input=buf.getvalue(), capture_output=True, timeout=30)
    sys.stdout.write(p.stdout.decode(errors="replace"))
    if p.stderr:
        sys.stderr.write(p.stderr.decode(errors="replace"))
    sys.exit(p.returncode)
finally:
    ssh.close()
PY
fi
