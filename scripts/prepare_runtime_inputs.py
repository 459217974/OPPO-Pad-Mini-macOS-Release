#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side runtime payload staging & verification helper for OPPO Pad Mini (OPD2515).

Because prebuilt Apple/Qualcomm/GPLv2-linked runtime blobs are NOT distributed in
Git or GitHub Releases, local `./unixnu payload` builds need 3 files under:
  work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/
    1. opd2515-gpu-addon.bin            (NGPUADD2: NativeAdrenoMetal + Shader Cache + BlueTool + AutoLogin)
    2. opd2515-owner-trust-gpu.bundle   (v2 trustcache bundle: Apple 26C5035r IPSW + owner CDHashes)
    3. data-<N>g.dbr                    (DBRDISK1 sparse APFS Data seed, UUID 5D3CFD95-EC1B-400C-9CB9-58D9ADC72197)

Subcommands:
  ota-gpu              Stage matching GPU and trust files for a source OTA without changing imported inputs.
  check                Read-only audit of runtime/, unixnu.local.toml, and build-time firmware inputs/.
  import-from-esp      [Existing users, ~3s] Import & verify all 3 runtime files from your own
                       p17 unixnu_esp backup image, mounted ESP directory, or existing local boot.img.
  build-data-seed      [New users, 0->1] Build data-ram2g.dbr + data-<N>g.dbr from local decrypted OS DMG.
  build-gpu-and-trust  [New users, 0->1] Compile BlueTool, fetch 26C5035r IPSW trustcaches via HTTP Range,
                       and assemble opd2515-gpu-addon.bin + opd2515-owner-trust-gpu.bundle.
  patch-autologin      Make AutoLogin in the configured GPU addon keep a login password changed on the tablet and
                       leave display and system sleep to System Settings (see patch_autologin).
                       build_and_audit.sh runs it before the payload is packed.
  check-camera         Read-only: is the CDHash of an OPDCamera build (a file, a hash, or those installed on the
                       tablet over ssh) in the owner trust bundle? AMFI refuses to start one that is not. Exit status
                       0 when it is, 1 when it is not, 3 when a camera's signature cannot be read, 4 when the
                       check cannot run.

Safety guarantee: 100% host-side. NEVER flashes, formats, or writes to any connected tablet or block device
(check-camera --pad only reads the installed extensions' signatures over ssh).
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from contextlib import ExitStack
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
# The OTA builder runs this file from the updater's helper directory. A daemon that predates adrenometal_patches.py
# copies the other helpers there without it; the upgraded app carries it.
if not (Path(__file__).resolve().parent / "adrenometal_patches.py").is_file():
    sys.path.insert(1, "/Applications/OPDTouchControl.app/Contents/Resources/ota")
from firmware_pins import describe_pins, fingerprint_file, matches_pin, read_pins
import adrenometal_patches

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_UNIXNU = ROOT / "work/UniXNU"
# The macOS build to work with. Another supported one is chosen with OPD_OS_BUILD.
OS_BUILD = os.environ.get("OPD_OS_BUILD") or "26C5035r"
if OS_BUILD not in ("26C5035r", "26C91"):
    raise SystemExit(f"OPD_OS_BUILD={OS_BUILD}: supported builds are 26C5035r and 26C91")
OS_PROFILE = {"26C5035r": "macos-27.3-26C5035r", "26C91": "macos-27.3.1-26C91"}[OS_BUILD]
RUNTIME_REL = Path(f"out/opd2515/{OS_PROFILE}/opd2515_macos/runtime")
ROOT_POLICY_REL = Path(f"out/opd2515/{OS_PROFILE}/opd2515_macos/tree/build/verified-root-{OS_BUILD}")
DEFAULT_VOLUME_UUID = "5D3CFD95-EC1B-400C-9CB9-58D9ADC72197"
DEFAULT_IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallSeed/"
    "53df7654-4865-4259-8dae-30177b76f104/"
    "UniversalMac_27.3_26C5035r_Restore.ipsw"
)
# Pinned macOS 27.3 (26C5035r) root window invariants (must match board.toml [root] and build_shngroot.py).
PINNED_ROOT_WINDOWS = (
    {
        "name": "OS",
        "volume_uuid": "84581E99-85BE-4957-AC53-2947E887B3E4",
        "image_bytes": 14493417472,
        "blocks": 3538432,
        "image_sha256": "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
        "table_sha256": "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0",
    },
    {
        "name": "SystemOS",
        "volume_uuid": "6678E466-2F88-4C56-9408-DC7361BAA0BA",
        "image_bytes": 2917138432,
        "blocks": 712192,
        "image_sha256": "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
        "table_sha256": "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608",
    },
    {
        "name": "App",
        "volume_uuid": "F2AEA010-C8EB-4AF8-92A9-4B90781CD668",
        "image_bytes": 54525952,
        "blocks": 13312,
        "image_sha256": "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
        "table_sha256": "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62",
    },
)
# Pinned SHA-256 of the 3 official macOS 27.3 (26C5035r) IPSW trustcache payloads
# (OS static, Cryptex1,SystemOS, Cryptex1,AppOS).
PINNED_IPSW_TRUSTCACHES = (
    ("OS", "05cc954fe7395ce37d838574f245403bdecd3ff345cdcbb1d7524984ce338f55"),
    ("Cryptex1,SystemOS", "28053cd170ead6c723f1d9e27ea8a0a5f94af91f19b961319751cfd8aa7b3eb3"),
    ("Cryptex1,AppOS", "1db4326f40b9e7a81d58da167bfc448a2f22479854beab0132ee18dd2e004c58"),
)
# macOS 27.3.1. The IPSW is read from a local file: no download address is recorded for it.
if OS_BUILD == "26C91":
    DEFAULT_IPSW_URL = "UniversalMac_27.3.1_26C91_Restore.ipsw"
    PINNED_ROOT_WINDOWS = (
        {
            "name": "OS",
            "volume_uuid": "F0E48403-5DA1-4FCB-9A47-9ECA8B7D9D5A",
            "image_bytes": 14392754176,
            "blocks": 3513856,
            "image_sha256": "efda5932e82e16be774cc93f6fb75072dfc8033f44f2c4a7bcfd0ebc90679f02",
            "table_sha256": "29fa0df669a063a30395ae6cb8e8dc5505251c159276c394e0e4db1f2ae6c4b8",
        },
        {
            "name": "SystemOS",
            "volume_uuid": "5D539B86-239C-47DB-AF3B-814AC7D54482",
            "image_bytes": 2923429888,
            "blocks": 713728,
            "image_sha256": "fb1c25bc24936addb7dbf524db6d57fb552abf5fdb4598d2631bbd28d5d2c4fc",
            "table_sha256": "8655ce8153ceabd7cdc1a85b73f4666d9f70d5e13e8dda356e0dedae64ae2e84",
        },
        {
            "name": "App",
            "volume_uuid": "8954AB8F-1EC7-4520-B41C-D1739B3E5597",
            "image_bytes": 52428800,
            "blocks": 12800,
            "image_sha256": "dce4486e4d8e380b32fff4500e10c60cd97ede2dccfa8a5e2b63f7a85d31a326",
            "table_sha256": "bbc798cbad51a084cab873bdc5006693a3b50b1b9fb897250f94a11957df6a12",
        },
    )
    PINNED_IPSW_TRUSTCACHES = (
        ("OS", "b075c7d1bd194789c2f518381d31b7f9bc627b583cacccfd5b818f818a6a784c"),
        ("Cryptex1,SystemOS", "fde0407708abb7f3e0308362405f6c41284d34fb2cf624f130364ac8d08571cd"),
        ("Cryptex1,AppOS", "f07dafa8f3ba8078b8f7d995b881357abeaab296ea3b07913f082aa45f59fa57"),
    )
GIB = 1024**3
PAGE = 4096
VROOT_HEADER_BYTES = 160
VROOT_SIGNATURE_BYTES = 384
VROOT_SIGNED_HEADER_BYTES = VROOT_HEADER_BYTES + VROOT_SIGNATURE_BYTES  # 544 B
VROOT_CONTENT_PREFIX_BYTES = 120
VROOT_MAX_POLICIES = 16


def vroot_content_prefix_for_window(w: dict) -> bytes:
    """Pack the 120-byte invariant VROOT01 content prefix for a root window spec."""
    prefix = struct.pack(
        "<8s4I2Q16s32s32s",
        b"VROOT01\x00",
        1,
        VROOT_HEADER_BYTES,
        PAGE,
        0,
        int(w["image_bytes"]),
        int(w["blocks"]),
        uuid.UUID(w["volume_uuid"]).bytes,
        bytes.fromhex(w["image_sha256"]),
        bytes.fromhex(w["table_sha256"]),
    )
    if len(prefix) != VROOT_CONTENT_PREFIX_BYTES:
        raise ValueError(f"Unexpected VROOT01 content prefix length {len(prefix)}")
    return prefix


def _validate_vroot_policy_prefix(policy: bytes, label: str = "policy") -> bytes:
    """Validate a VROOT01 signed policy blob and return its 120-byte invariant content prefix."""
    if len(policy) < VROOT_SIGNED_HEADER_BYTES:
        raise ValueError(f"{label}: policy too small ({len(policy)} B < {VROOT_SIGNED_HEADER_BYTES} B)")
    magic, ver, hsz, bsz, flags, img_b, cnt = struct.unpack_from("<8s4I2Q", policy, 0)
    if magic != b"VROOT01\x00" or ver != 1 or hsz != VROOT_HEADER_BYTES or bsz != PAGE or flags != 0:
        raise ValueError(f"{label}: invalid VROOT01 header fields")
    if img_b == 0 or cnt != (img_b + PAGE - 1) // PAGE:
        raise ValueError(f"{label}: invalid VROOT01 image_bytes/blocks ({img_b}, {cnt})")
    if len(policy) not in (VROOT_SIGNED_HEADER_BYTES, VROOT_SIGNED_HEADER_BYTES + cnt * 32):
        raise ValueError(f"{label}: unexpected policy length {len(policy)} B for {cnt} blocks")
    return bytes(policy[:VROOT_CONTENT_PREFIX_BYTES])


def _canonical_vroot_content_sha256(prefixes: list[bytes]) -> str:
    """Compute canonical VROOTC01 SHA-256 over 120-byte VROOT01 content prefixes sorted by volume_uuid."""
    if not (1 <= len(prefixes) <= VROOT_MAX_POLICIES):
        raise ValueError(f"Invalid VROOTC01 policy count {len(prefixes)}")
    for p in prefixes:
        if len(p) != VROOT_CONTENT_PREFIX_BYTES:
            raise ValueError(f"Invalid VROOT01 prefix length {len(p)}")
    ordered = sorted(prefixes, key=lambda p: p[40:56])
    for i in range(1, len(ordered)):
        if ordered[i - 1][40:56] == ordered[i][40:56]:
            raise ValueError("Duplicate volume_uuid in VerifiedRoot policy set")
    payload = b"VROOTC01" + struct.pack("<I", len(ordered)) + b"".join(ordered)
    return hashlib.sha256(payload).hexdigest()


def compute_root_content_sha256_from_windows(windows=PINNED_ROOT_WINDOWS) -> str:
    """Compute canonical VROOTC01 SHA-256 directly from pinned root window descriptors."""
    return _canonical_vroot_content_sha256([vroot_content_prefix_for_window(w) for w in windows])


def compute_root_content_sha256_from_bundle(data: bytes) -> str:
    """Compute canonical VROOTC01 SHA-256 from a serialized VROOTB01 bundle (kernel.macho.vroot)."""
    if len(data) < 32 or data[:8] != b"VROOTB01":
        raise ValueError("Invalid VROOTB01 bundle magic")
    ver, count, total_len = struct.unpack_from("<QQQ", data, 8)
    if ver != 1 or total_len != len(data) or not (1 <= count <= VROOT_MAX_POLICIES):
        raise ValueError(f"Malformed VROOTB01 bundle header (ver={ver}, count={count}, total={total_len})")
    cursor = 32 + 16 * count
    if cursor > len(data):
        raise ValueError("Truncated VROOTB01 entry table")
    prefixes: list[bytes] = []
    for i in range(count):
        offset, size = struct.unpack_from("<QQ", data, 32 + 16 * i)
        if offset != cursor or size < VROOT_SIGNED_HEADER_BYTES or size > len(data) - cursor:
            raise ValueError(f"VROOTB01 entry[{i}] bounds invalid (off={offset}, size={size})")
        prefixes.append(_validate_vroot_policy_prefix(data[offset : offset + size], f"VROOTB01[{i}]"))
        cursor += size
    if cursor != len(data):
        raise ValueError(f"Trailing bytes in VROOTB01 bundle ({cursor} != {len(data)})")
    return _canonical_vroot_content_sha256(prefixes)


def compute_root_content_sha256_from_policy_dir(policy_dir: Path, windows=PINNED_ROOT_WINDOWS) -> str:
    """Compute canonical VROOTC01 SHA-256 from verified-root-26C5035r/*/manifest.header.bin."""
    prefixes: list[bytes] = []
    for w in windows:
        hdr_p = policy_dir / w["name"] / "manifest.header.bin"
        if not hdr_p.is_file():
            raise ValueError(f"Missing root policy header: {hdr_p}")
        prefixes.append(_validate_vroot_policy_prefix(hdr_p.read_bytes(), str(hdr_p)))
    return _canonical_vroot_content_sha256(prefixes)


PINNED_ROOT_CONTENT_SHA256 = compute_root_content_sha256_from_windows(PINNED_ROOT_WINDOWS)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _addon_records(path: Path):
    if not path.is_file():
        raise ValueError(f"GPU addon not found: {path}")
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"NGPUADD2":
        raise ValueError(f"{path}: invalid magic (expected NGPUADD2)")
    count, reserved, total_bytes = struct.unpack_from("<IIQ", data, 8)
    if reserved != 0 or total_bytes != len(data) or count == 0 or count > 4096:
        raise ValueError(f"{path}: malformed NGPUADD2 header (count={count}, total={total_bytes}, actual={len(data)})")
    at = 24
    seen = set()
    for _ in range(count):
        start = at
        if at + 24 > len(data):
            raise ValueError(f"{path}: truncated NGPUADD2 entry header at {at}")
        plen, _mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        if plen == 0 or plen > 160 or at + ((plen + 7) & ~7) > len(data):
            raise ValueError(f"{path}: invalid NGPUADD2 path length {plen}")
        raw_name = data[at : at + plen]
        if raw_name[-1] != 0:
            raise ValueError(f"{path}: unterminated NGPUADD2 entry name")
        name = raw_name[:-1].decode("utf-8")
        at += (plen + 7) & ~7
        if at + ((packed + 7) & ~7) > len(data):
            raise ValueError(f"{path}: truncated NGPUADD2 payload for {name}")
        body = zlib.decompress(data[at : at + packed])
        if len(body) != size:
            raise ValueError(f"{path}: decompressed size mismatch for {name} ({len(body)} != {size})")
        at += (packed + 7) & ~7
        if name in seen:
            raise ValueError(f"Duplicate GPU addon entry: {name}")
        seen.add(name)
        yield name, data[start:at], body
    if at != len(data):
        raise ValueError(f"{path}: trailing bytes after NGPUADD2 entries ({at} != {len(data)})")


def validate_gpu_addon(path: Path) -> dict:
    """Validate NGPUADD2 container format and list its member paths."""
    entries = [name for name, _, _ in _addon_records(path)]
    has_metal = any(e.endswith("NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal") for e in entries)
    has_bluetool = "sbin/BlueTool" in entries
    has_boot_shim = "bootshim/apfs_boot_util" in entries
    return {
        "path": str(path),
        "bytes": path.stat().st_size,
        "sha256": sha256_file(path),
        "entry_count": len(entries),
        "has_native_adreno_metal": has_metal,
        "has_bluetool": has_bluetool,
        "has_boot_shim": has_boot_shim,
        "entries": entries,
    }


# The kernel writes the addon's Library/ files to the Data volume at every boot, before launchd starts, and
# org.unixnu.autologin then runs install.sh. Both jobs come from UniXNU scripts/make-macos-autologin-addon.py, which sets
# up unattended lab tablets. install.sh runs with `set -eu` and stops where it checks that the account it was built for
# exists; the lines after that set up automatic login and remote login for that account.
# patch_autologin() makes these changes, so that the tablet behaves like a Mac that logs in by itself:
#   - Its kcpassword holds the build-time password, so it may only fill in a missing /etc/kcpassword: replacing the file
#     would undo a password the user changed.
#   - install.sh sets display and system sleep to never at every boot. It sets macOS's own defaults instead, once, and
#     only where display sleep is still never for every power source; after that the times of System Settings stand. This
#     runs before the account check, so it does not depend on the account name.
#   - install.sh sets the screen saver of that account to never at every boot. That line is removed.
#   - Addons patched at commit b29e035f carry a once-only block in place of the never line, after the account check
#     (SLEEP_DEFAULTS_AFTER_ACCOUNT). That block is replaced by the one before the account check.
#   - org.unixnu.desktop-awake runs `caffeinate -d -i -s` for as long as the system is up, which holds off display and
#     system sleep. Its job is written disabled; the plist stays, so an addon without this change enables it again.
# Each change is made where its part of the addon has the expected form and reported where it does not; the other
# changes are made either way.
AUTOLOGIN_INSTALLER = b"Library/Application Support/UniXNU/AutoLogin/install.sh"
DESKTOP_AWAKE_JOB = b"Library/LaunchDaemons/org.unixnu.desktop-awake.plist"
AUTOLOGIN_BASE = b"base='/Library/Application Support/UniXNU/AutoLogin'\n"
KCPASSWORD_REPLACE = b'if ! /usr/bin/cmp -s "$base/kcpassword" /private/etc/kcpassword; then\n'
KCPASSWORD_FILL_IN = b"if [ ! -e /private/etc/kcpassword ]; then\n"
SLEEP_NEVER = b"/usr/bin/pmset -a displaysleep 0 sleep 0 || /usr/bin/logger -t UniXNUAutoLogin 'pmset failed'\n"
SCREENSAVER_NEVER = (b'/usr/bin/sudo -H -u "$user" /usr/bin/defaults -currentHost write com.apple.screensaver idleTime -int 0'
                     b" || /usr/bin/logger -t UniXNUAutoLogin 'Screensaver preference failed'\n")
# A Mac's defaults: display sleep after 2 minutes on battery and 10 on the adapter, system sleep 1 minute after that.
# The marker is written once the times are known to be set, so a pmset that fails is tried again at the next boot.
SLEEP_DEFAULTS_ONCE = (
    b'if [ ! -e "$base/sleep-defaults" ] && custom=$(/usr/bin/pmset -g custom) && [ -n "$custom" ]; then\n'
    b"    if printf '%s\\n' \"$custom\" | /usr/bin/awk '$1 == \"displaysleep\" && $2 != 0 { set = 1 } END { exit !set }' ||\n"
    b"        { /usr/bin/pmset -b displaysleep 2 sleep 1 && /usr/bin/pmset -c displaysleep 10 sleep 1; }; then\n"
    b'        /usr/bin/touch "$base/sleep-defaults" || :\n'
    b"    else\n"
    b"        /usr/bin/logger -t UniXNUAutoLogin 'pmset failed'\n"
    b"    fi\n"
    b"fi\n"
)
# The block that patch_autologin of commit b29e035f puts in place of SLEEP_NEVER, after the account check.
SLEEP_DEFAULTS_AFTER_ACCOUNT = (
    b'if [ ! -e "$base/sleep-defaults" ]; then\n'
    b"    if ! /usr/bin/pmset -g custom | /usr/bin/awk '$1 == \"displaysleep\" && $2 != 0 { set = 1 } END { exit !set }'; then\n"
    b"        /usr/bin/pmset -b displaysleep 2 sleep 1 && /usr/bin/pmset -c displaysleep 10 sleep 1 ||\n"
    b"            /usr/bin/logger -t UniXNUAutoLogin 'pmset failed'\n"
    b"    fi\n"
    b'    /usr/bin/touch "$base/sleep-defaults" || :\n'
    b"fi\n"
)


def _autologin_installer(script: bytes) -> tuple[bytes, list[str]]:
    problems = []
    if KCPASSWORD_FILL_IN not in script:
        if script.count(KCPASSWORD_REPLACE) == 1:
            script = script.replace(KCPASSWORD_REPLACE, KCPASSWORD_FILL_IN)
        else:
            problems.append("AutoLogin/install.sh handles /etc/kcpassword in an unknown way; "
                            "it may replace a login password changed on the tablet")
    if SLEEP_DEFAULTS_ONCE not in script:
        never = script.count(SLEEP_NEVER) + script.count(SLEEP_DEFAULTS_AFTER_ACCOUNT)
        if never == 1 and script.count(AUTOLOGIN_BASE) == 1:
            script = (script.replace(SLEEP_NEVER, b"").replace(SLEEP_DEFAULTS_AFTER_ACCOUNT, b"")
                      .replace(AUTOLOGIN_BASE, AUTOLOGIN_BASE + SLEEP_DEFAULTS_ONCE))
        else:
            problems.append("AutoLogin/install.sh sets the sleep times in an unknown way; it may set them to never at boot")
    script = script.replace(SCREENSAVER_NEVER, b"")
    if b"idleTime" in script:
        problems.append("AutoLogin/install.sh sets the screen saver in an unknown way; it may set it to never at boot")
    return script, problems


def _disabled_job(data: bytes) -> tuple[bytes, list[str]]:
    try:
        job = plistlib.loads(data)
    except Exception:  # plistlib raises several types for damaged input
        return data, ["org.unixnu.desktop-awake.plist is not a property list; it may keep the display and the system awake"]
    if job.get("Disabled") is True:
        return data, []
    job["Disabled"] = True
    return plistlib.dumps(job), []


def patch_autologin(path: Path, out: Path | None = None) -> tuple[bool, list[str]]:
    """Apply the AutoLogin changes above to a GPU addon. Returns whether it changed, and what could not be changed.

    The result replaces `path`, or goes to `out`, which is written only when something changed. All other entries are
    copied without being unpacked. An addon without AutoLogin is left alone.
    """
    path = path.resolve()
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"NGPUADD2":
        raise ValueError(f"{path}: invalid magic (expected NGPUADD2)")
    edits = {AUTOLOGIN_INSTALLER + b"\0": _autologin_installer, DESKTOP_AWAKE_JOB + b"\0": _disabled_job}
    parts, at, copied, problems = [data[:24]], 24, 24, []
    for _ in range(struct.unpack_from("<I", data, 8)[0]):
        entry = at
        plen, mode, _size, packed = struct.unpack_from("<IIQQ", data, at)
        body_at = at + 24 + ((plen + 7) & ~7)
        at = body_at + ((packed + 7) & ~7)
        edit = edits.get(data[entry + 24 : entry + 24 + plen])
        if not edit:
            continue
        old = zlib.decompress(data[body_at : body_at + packed])
        new, found = edit(old)
        problems += [f"{path}: {problem}" for problem in found]
        if new == old:
            continue
        body = zlib.compress(new, 9)
        parts += [data[copied:entry], struct.pack("<IIQQ", plen, mode, len(new), len(body)), data[entry + 24 : body_at],
                  body, bytes(-len(body) % 8)]
        copied = at
    if len(parts) == 1:
        return False, problems
    parts.append(data[copied:])
    result = b"".join(parts)
    result = result[:16] + struct.pack("<Q", len(result)) + result[24:]
    target = (out or path).resolve()
    fd, tmp = tempfile.mkstemp(prefix=target.name + ".", dir=target.parent)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(result)
        shutil.copymode(path, tmp)
        os.replace(tmp, target)
    except BaseException:
        os.unlink(tmp)
        raise
    return True, problems


def validate_trust_bundle(path: Path) -> dict:
    """Validate DarwinBoot ValidTrustCaches structure (strictly sorted v2 modules)."""
    if not path.is_file():
        raise ValueError(f"TrustCache bundle not found: {path}")
    data = path.read_bytes()
    if len(data) < 8:
        raise ValueError(f"{path}: too small ({len(data)} B)")
    count = struct.unpack_from("<I", data, 0)[0]
    if not (1 <= count <= 128) or len(data) < 4 + 4 * count:
        raise ValueError(f"{path}: invalid trust bundle module count {count}")
    module_counts: list[int] = []
    for i in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * i)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * i)[0] if i + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) != 0 or end > len(data) or end - start < 24:
            raise ValueError(f"{path}: invalid module[{i}] bounds [{start}, {end})")
        version = struct.unpack_from("<I", data, start)[0]
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if version != 2 or end - start != 24 + entries * 24:
            raise ValueError(f"{path}: module[{i}] invalid v2 layout (ver={version}, entries={entries}, len={end - start})")
        prev_hash: bytes | None = None
        for e in range(entries):
            at = start + 24 + e * 24
            h = data[at : at + 20]
            htype = data[at + 20]
            if not (1 <= htype <= 4):
                raise ValueError(f"{path}: module[{i}] entry {e} invalid hash_type={htype}")
            if prev_hash is not None and h <= prev_hash:
                raise ValueError(f"{path}: module[{i}] entry {e} CDHashes not strictly ascending")
            prev_hash = h
        module_counts.append(entries)
    return {
        "path": str(path),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "module_count": count,
        "entries_per_module": module_counts,
        "total_entries": sum(module_counts),
    }


def validate_dbr_seed(path: Path, expected_uuid: str = DEFAULT_VOLUME_UUID) -> dict:
    """Validate DBRDISK1 header, extents, logical GiB size, and APFS volume UUID."""
    if not path.is_file():
        raise ValueError(f"Data seed not found: {path}")
    blob = path.read_bytes()
    if len(blob) < 32 or blob[:8] != b"DBRDISK1":
        raise ValueError(f"{path}: invalid magic (expected DBRDISK1)")
    _magic, version, page, logical, count = struct.unpack_from("<8sIIQQ", blob, 0)
    if version != 1 or page != PAGE or logical == 0 or (logical % PAGE) != 0:
        raise ValueError(f"{path}: invalid DBRDISK1 header (ver={version}, page={page}, logical={logical})")
    if count > 65536 or count > (len(blob) - 32) // 16:
        raise ValueError(f"{path}: invalid extent count {count}")
    cursor = 32 + 16 * count
    end = 0
    found_uuids: set[str] = set()
    for i in range(count):
        offset, length = struct.unpack_from("<QQ", blob, 32 + 16 * i)
        if not length or ((offset | length) % PAGE) != 0 or offset < end or offset > logical or length > logical - offset or length > len(blob) - cursor:
            raise ValueError(f"{path}: invalid extent[{i}] (off={offset}, len={length})")
        view = memoryview(blob)[cursor : cursor + length]
        for at in range(0, length, PAGE):
            blk = view[at : at + PAGE]
            if blk[32:36] == b"APSB":
                found_uuids.add(str(uuid.UUID(bytes=bytes(blk[240:256]))).upper())
        end = offset + length
        cursor += length
    if cursor != len(blob):
        raise ValueError(f"{path}: trailing bytes after extents ({cursor} != {len(blob)})")
    if expected_uuid and expected_uuid.upper() not in found_uuids:
        raise ValueError(
            f"{path}: APFS Data volume UUID {expected_uuid.upper()} not found (found: {sorted(found_uuids)})"
        )
    logical_gib = logical // GIB if (logical % GIB) == 0 else None
    return {
        "path": str(path),
        "encoded_bytes": len(blob),
        "encoded_sha256": hashlib.sha256(blob).hexdigest(),
        "logical_bytes": logical,
        "logical_gib": logical_gib,
        "extent_count": count,
        "volume_uuids": sorted(found_uuids),
    }


def _verify_vroot_signature(header: bytes, key: bytes) -> bool:
    """Verify the fixed RSA-3072/SHA-256 PKCS#1 v1.5 signature in a VROOT01 header."""
    # The caller has already checked the signed-header length and VROOTKEY
    # format (3072-bit odd modulus, exponent 65537).
    modulus = int.from_bytes(key[8:-3], "big")
    signature = int.from_bytes(header[VROOT_HEADER_BYTES:], "big")
    if signature >= modulus:
        return False

    # RFC 8017 sections 8.2.2 and 9.2: compare the complete recovered encoding
    # with EMSA-PKCS1-v1_5, including padding and the SHA-256 DigestInfo prefix.
    digest_info = (bytes.fromhex("3031300d060960864801650304020105000420")
                   + hashlib.sha256(header[:VROOT_HEADER_BYTES]).digest())
    padding = b"\xff" * (VROOT_SIGNATURE_BYTES - len(digest_info) - 3)
    expected = b"\x00\x01" + padding + b"\x00" + digest_info
    recovered = pow(signature, 65537, modulus).to_bytes(VROOT_SIGNATURE_BYTES, "big")
    return recovered == expected


def validate_root_policies(policy_dir: Path) -> dict:
    """Validate verified-root-26C5035r/{OS,SystemOS,App}/{manifest.header.bin,trusted-key.bin,verification.json}."""
    if not policy_dir.is_dir():
        raise ValueError(f"Root policy directory not found: {policy_dir}")
    anchors: set[bytes] = set()
    windows_info: dict[str, dict] = {}
    for w in PINNED_ROOT_WINDOWS:
        name = w["name"]
        wdir = policy_dir / name
        rec_p = wdir / "verification.json"
        key_p = wdir / "trusted-key.bin"
        hdr_p = wdir / "manifest.header.bin"
        for p in (rec_p, key_p, hdr_p):
            if not p.is_file():
                raise ValueError(f"Missing root policy file: {p}")
        rec = json.loads(rec_p.read_text(encoding="utf-8"))
        key = key_p.read_bytes()
        hdr = hdr_p.read_bytes()
        key_sha = hashlib.sha256(key).hexdigest()
        if (
            len(key) != 395 or key[:8] != b"VROOTKEY" or key[-3:] != b"\x01\x00\x01"
            or not (key[8] & 0x80) or not (key[-4] & 1)
        ):
            raise ValueError(f"{key_p}: invalid 395-byte RSA-3072 VROOTKEY anchor")
        if len(hdr) != 544 or hdr[:8] != b"VROOT01\x00":
            raise ValueError(f"{hdr_p}: invalid 544-byte VROOT01 signed header")
        magic, ver, hsz, bsz, flags, img_b, cnt, vol_u, img_h, tbl_h, key_h, gen = struct.unpack_from(
            "<8s4I2Q16s32s32s32sQ", hdr, 0
        )
        if (
            magic != b"VROOT01\x00"
            or ver != 1
            or hsz != 160
            or bsz != 4096
            or flags != 0
            or img_b != w["image_bytes"]
            or cnt != w["blocks"]
            or str(uuid.UUID(bytes=vol_u)).upper() != w["volume_uuid"]
            or img_h.hex() != w["image_sha256"]
            or tbl_h.hex() != w["table_sha256"]
            or key_h.hex() != key_sha
            or gen < 1
        ):
            raise ValueError(f"{hdr_p}: header fields do not match pinned {OS_BUILD} {name} invariants")
        if not _verify_vroot_signature(hdr, key):
            raise ValueError(f"{hdr_p}: invalid RSA-3072 signature for {name}")
        if (
            rec.get("real_c_signature_and_block_verification") is not True
            or rec.get("original_image_modified") is not False
            or rec.get("image_bytes") != w["image_bytes"]
            or rec.get("blocks_verified") != w["blocks"]
            or rec.get("image_sha256") != w["image_sha256"]
            or rec.get("volume_uuid") != w["volume_uuid"]
            or rec.get("trusted_key_sha256") != key_sha
            or rec.get("generation") != gen
        ):
            raise ValueError(f"{rec_p}: verification record disagrees with header/pins")
        anchors.add(key)
        windows_info[name] = {"blocks": cnt, "generation": gen}
    if len(anchors) != 1:
        raise ValueError(f"{policy_dir}: OS/SystemOS/App do not share a single owner key anchor")
    anchor_sha = hashlib.sha256(next(iter(anchors))).hexdigest()
    content_sha = compute_root_content_sha256_from_policy_dir(policy_dir)
    if content_sha != PINNED_ROOT_CONTENT_SHA256:
        raise ValueError(
            f"{policy_dir}: canonical VROOTC01 digest {content_sha} != pinned {PINNED_ROOT_CONTENT_SHA256}"
        )
    return {
        "path": str(policy_dir),
        "trusted_key_sha256": anchor_sha,
        "root_content_sha256": content_sha,
        "windows": windows_info,
    }


def ensure_root_policies(unixnu_dir: Path, force: bool = False) -> dict:
    """Ensure tree/build/verified-root-26C5035r exists with owner-signed 544-byte VROOT01 headers.

    Signs the pinned macOS 27.3 (26C5035r) image & 4 KiB hash-table SHA-256 digests with a fresh
    local RSA-3072 owner key (never committed to Git). Matches `kits/VerifiedRoot/tools/manifest.py`
    and `scripts/unixnu/root_policies.py` byte-for-byte without requiring 16.4 GiB of DMGs on disk.
    """
    policy_dir = unixnu_dir / ROOT_POLICY_REL
    if not force and policy_dir.is_dir():
        try:
            return validate_root_policies(policy_dir)
        except ValueError:
            pass

    openssl = shutil.which("openssl")
    if not openssl:
        raise RuntimeError("`openssl` is required to generate local RSA-3072 VerifiedRoot policies")

    with tempfile.TemporaryDirectory(prefix="opd-vroot-policy-") as td:
        td_p = Path(td)
        priv_pem = td_p / "owner.pem"
        pub_pem = td_p / "owner-public.pem"
        subprocess.run([openssl, "genrsa", "-out", str(priv_pem), "3072"], check=True, capture_output=True)
        subprocess.run(
            [openssl, "rsa", "-in", str(priv_pem), "-pubout", "-out", str(pub_pem)],
            check=True, capture_output=True,
        )
        txt = subprocess.check_output([openssl, "rsa", "-pubin", "-in", str(pub_pem), "-text", "-noout"], text=True)
        if not re.search(r"(?:Exponent|exponent):\s*65537\b", txt):
            raise RuntimeError("Generated RSA-3072 key does not use exponent 65537")
        mod_line = subprocess.check_output([openssl, "rsa", "-pubin", "-in", str(pub_pem), "-modulus", "-noout"], text=True)
        modulus = bytes.fromhex(mod_line.strip().split("=", 1)[1])
        if len(modulus) != 384 or not (modulus[0] & 0x80) or not (modulus[-1] & 1):
            raise RuntimeError("Generated RSA-3072 key has unexpected modulus")
        anchor = b"VROOTKEY" + modulus + b"\x01\x00\x01"
        anchor_digest = hashlib.sha256(anchor).digest()
        anchor_hex = anchor_digest.hex()

        staged = td_p / f"verified-root-{OS_BUILD}"
        for w in PINNED_ROOT_WINDOWS:
            name = w["name"]
            wdir = staged / name
            wdir.mkdir(parents=True)
            header = struct.pack(
                "<8s4I2Q16s32s32s32sQ",
                b"VROOT01\x00",
                1,
                160,
                4096,
                0,
                w["image_bytes"],
                w["blocks"],
                uuid.UUID(w["volume_uuid"]).bytes,
                bytes.fromhex(w["image_sha256"]),
                bytes.fromhex(w["table_sha256"]),
                anchor_digest,
                1,
            )
            hdr_raw = td_p / f"{name}.header.bin"
            sig_raw = td_p / f"{name}.sig.bin"
            hdr_raw.write_bytes(header)
            subprocess.run(
                [openssl, "dgst", "-sha256", "-sign", str(priv_pem), "-out", str(sig_raw), str(hdr_raw)],
                check=True, capture_output=True,
            )
            sig = sig_raw.read_bytes()
            if len(sig) != 384:
                raise RuntimeError(f"Unexpected RSA-3072 signature length {len(sig)} for {name}")
            subprocess.run(
                [openssl, "dgst", "-sha256", "-verify", str(pub_pem), "-signature", str(sig_raw), str(hdr_raw)],
                check=True, capture_output=True,
            )
            (wdir / "manifest.header.bin").write_bytes(header + sig)
            (wdir / "trusted-key.bin").write_bytes(anchor)
            record = {
                "image_bytes": w["image_bytes"],
                "blocks_verified": w["blocks"],
                "image_sha256": w["image_sha256"],
                "volume_uuid": w["volume_uuid"],
                "generation": 1,
                "trusted_key_sha256": anchor_hex,
                "real_c_signature_and_block_verification": True,
                "original_image_modified": False,
                "host_only": True,
                "boot_root_authenticated": False,
                "qemu_tested": False,
                "hardware_tested": False,
            }
            (wdir / "verification.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

        policy_dir.parent.mkdir(parents=True, exist_ok=True)
        tmp_dst = policy_dir.with_name(policy_dir.name + ".tmp")
        if tmp_dst.exists():
            shutil.rmtree(tmp_dst)
        shutil.copytree(staged, tmp_dst)
        if policy_dir.exists():
            shutil.rmtree(policy_dir)
        os.replace(tmp_dst, policy_dir)

    return validate_root_policies(policy_dir)


def parse_unixnu_local_toml(toml_path: Path) -> dict[str, str]:
    """Minimal key=value parser for [build] in unixnu.local.toml (Python 3.9+ compatible)."""
    if not toml_path.is_file():
        return {}
    out: dict[str, str] = {}
    for raw in toml_path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        m = re.match(r'^([A-Za-z0-9_]+)\s*=\s*"([^"]*)"$', line)
        if m:
            out[m.group(1)] = m.group(2)
    return out


def update_local_toml_key(toml_path: Path, key: str, value: str) -> bool:
    """Update or append a string key in unixnu.local.toml. Returns True if modified."""
    if not toml_path.is_file():
        return False
    lines = toml_path.read_text(encoding="utf-8").splitlines()
    pat = re.compile(rf'^(\s*{re.escape(key)}\s*=\s*)"[^"]*"(.*)$')
    replaced = False
    new_lines: list[str] = []
    for ln in lines:
        m = pat.match(ln)
        if m and not replaced:
            new_lines.append(f'{m.group(1)}"{value}"{m.group(2)}')
            replaced = True
        else:
            new_lines.append(ln)
    if not replaced:
        new_lines.append(f'{key} = "{value}"')
    new_txt = "\n".join(new_lines) + "\n"
    if new_txt != toml_path.read_text(encoding="utf-8"):
        toml_path.write_text(new_txt, encoding="utf-8")
        return True
    return False


def _extract_fat32_files(fat_img: Path, rel_paths: dict[str, Path]) -> list[str]:
    """Copy files out of a FAT32 image using mtools (mcopy) or macOS hdiutil."""
    copied: list[str] = []
    if shutil.which("mcopy"):
        for fat_rel, dst in rel_paths.items():
            r = subprocess.run(
                ["mcopy", "-o", "-i", str(fat_img), f"::/{fat_rel.lstrip('/')}", str(dst)],
                capture_output=True,
                text=True,
            )
            if r.returncode == 0 and dst.is_file():
                copied.append(fat_rel)
        return copied

    if shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory(prefix="opd-rt-mnt-") as mnt:
            raw = subprocess.check_output(
                [
                    "hdiutil", "attach", "-readonly", "-nobrowse", "-noverify",
                    "-mountpoint", mnt, "-imagekey", "diskimage-class=CRawDiskImage",
                    "-plist", str(fat_img),
                ]
            )
            pl = plistlib.loads(raw)
            dev = next(
                (e["dev-entry"] for e in pl.get("system-entities", []) if e.get("dev-entry")),
                None,
            )
            try:
                mnt_p = Path(mnt)
                for fat_rel, dst in rel_paths.items():
                    src = mnt_p / fat_rel.lstrip("/")
                    if src.is_file():
                        shutil.copy2(src, dst)
                        copied.append(fat_rel)
            finally:
                if dev:
                    subprocess.run(["hdiutil", "detach", dev, "-force"], capture_output=True)
        return copied

    raise RuntimeError("Need either `mtools` (mcopy) or macOS `hdiutil` to read FAT32 images")


def _extract_ramdisk_from_bootimg(boot_img: Path, out_fat: Path) -> None:
    src = boot_img
    with tempfile.TemporaryDirectory(prefix="opd-bootimg-zst-") as td:
        if src.suffix == ".zst" or src.read_bytes()[:4] == b"\x28\xb5\x2f\xfd":
            if not shutil.which("zstd"):
                raise RuntimeError("`zstd` is required to read .img.zst boot images")
            decompressed = Path(td) / "boot.img"
            subprocess.run(["zstd", "-d", "-f", "-q", str(src), "-o", str(decompressed)], check=True)
            src = decompressed
        with src.open("rb") as f:
            hdr = f.read(4096)
            if len(hdr) < 4096 or hdr[:8] != b"ANDROID!":
                raise ValueError(f"{boot_img}: not a valid Android boot image (missing ANDROID! magic)")
            kernel_size, _, ramdisk_size, _, _, _, _, page_size, hdr_ver = struct.unpack_from("<9I", hdr, 8)
            if hdr_ver != 0 or page_size not in (2048, 4096):
                raise ValueError(f"Unsupported Android boot header ver={hdr_ver}, page={page_size}")
            r_off = page_size + ((kernel_size + page_size - 1) // page_size) * page_size
            f.seek(r_off)
            ramdisk = f.read(ramdisk_size)
            if len(ramdisk) != ramdisk_size:
                raise ValueError(f"{boot_img}: truncated ramdisk payload")
            out_fat.write_bytes(ramdisk)


def cmd_check(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    local_toml = unixnu_dir / "unixnu.local.toml"
    cfg = parse_unixnu_local_toml(local_toml)

    def resolve_cfg(key: str, default_name: str) -> Path:
        val = cfg.get(key)
        if val:
            p = Path(val)
            return p if p.is_absolute() else (unixnu_dir / p)
        return runtime_dir / default_name

    gpu_path = resolve_cfg("gpu_addon", "opd2515-gpu-addon.bin")
    trust_path = resolve_cfg("owner_trust_cache", "opd2515-owner-trust-gpu.bundle")
    data_path = resolve_cfg("data_ramdisk", "data-306g.dbr")

    print("=" * 72)
    print("  OPD2515 Local Build Inputs & Runtime Readiness Audit (Read-Only)")
    print("=" * 72)
    errors: list[str] = []

    if local_toml.is_file():
        print(f"  [PASS] unixnu.local.toml: {local_toml}")
    else:
        errors.append(f"Missing {local_toml} (run: bash scripts/setup_build.sh)")
        print(f"  [FAIL] missing unixnu.local.toml -> run: bash scripts/setup_build.sh")

    # 1. Build-time vendor firmware pins
    for pins_rel, inp_rel in (
        ("board/opd2515/configs/gpu-firmware.pins", "inputs/gpu-firmware"),
        ("board/opd2515/configs/wifi-bdf.pins", "inputs/wifi-bdf"),
    ):
        pins_file = ROOT / pins_rel
        inp_dir = ROOT / inp_rel
        try:
            pins = read_pins(pins_file)
        except (OSError, ValueError) as err:
            errors.append(f"Invalid build firmware pins {pins_rel}: {err}")
            print(f"  [FAIL] {pins_rel}: {err}")
            continue
        ok_cnt = 0
        for fname, variants in pins.items():
            target = inp_dir / fname
            if not target.is_file():
                errors.append(f"Missing build firmware {inp_rel}/{fname}")
                print(f"  [FAIL] {inp_rel}/{fname} missing (run: bash scripts/extract_vendor_fw.sh --for-build)")
                continue
            digest, size = fingerprint_file(target)
            if not matches_pin(variants, digest, size):
                errors.append(f"SHA-256/size mismatch for {inp_rel}/{fname}")
                print(f"  [FAIL] {inp_rel}/{fname} got size={size} sha256={digest}, "
                      f"expected {describe_pins(variants)}")
            else:
                ok_cnt += 1
        if ok_cnt:
            print(f"  [PASS] {inp_rel}/ ({ok_cnt} pinned firmware blobs verified)")

    # 2. Runtime payload files
    for label, path, fn in (
        ("gpu_addon", gpu_path, validate_gpu_addon),
        ("owner_trust_cache", trust_path, validate_trust_bundle),
        ("data_ramdisk", data_path, validate_dbr_seed),
    ):
        try:
            meta = fn(path)
            if label == "gpu_addon":
                if not meta["has_native_adreno_metal"]:
                    errors.append(f"{path}: missing NativeAdrenoMetal.bundle")
                    print(f"  [FAIL] {label}: missing NativeAdrenoMetal.bundle in {path.name}")
                else:
                    bt_note = "+ BlueTool" if meta["has_bluetool"] else "(no BlueTool!)"
                    print(f"  [PASS] {label}: {path.name} ({meta['bytes']:,} B, {meta['entry_count']} files {bt_note})")
            elif label == "owner_trust_cache":
                print(f"  [PASS] {label}: {path.name} ({meta['bytes']:,} B, {meta['module_count']} modules, {meta['total_entries']} CDHashes)")
            else:
                gib_s = f"{meta['logical_gib']} GiB" if meta["logical_gib"] else f"{meta['logical_bytes']} B"
                print(f"  [PASS] {label}: {path.name} ({meta['encoded_bytes']:,} B packed -> {gib_s}, UUID OK)")
        except Exception as err:
            errors.append(f"{label}: {err}")
            print(f"  [FAIL] {label}: {err}")

    # 3. VerifiedRoot signed header policies (required by ./unixnu kernel)
    policy_dir = unixnu_dir / ROOT_POLICY_REL
    try:
        pmeta = validate_root_policies(policy_dir)
        print(
            f"  [PASS] root_policies: verified-root-{OS_BUILD} "
            f"(OS/SystemOS/App, content={pmeta['root_content_sha256'][:16]}..., key={pmeta['trusted_key_sha256'][:16]}...)"
        )
    except Exception as err:
        errors.append(f"root_policies: {err}")
        print(f"  [FAIL] root_policies: {err} (run: python3 scripts/prepare_runtime_inputs.py build-root-policies)")

    print("-" * 72)
    if errors:
        print(f"Status: NOT READY ({len(errors)} issue(s) found)")
        print("  Existing v0.1.0-v0.4.0 users (fastest ~3s):")
        print("    python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img esp-backup/unixnu_esp-backup.img")
        print("  New users (0->1 from scratch):")
        print("    python3 scripts/prepare_runtime_inputs.py build-data-seed --gib 306")
        print("    python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin")
        return 1
    print("Status: ALL READY — run `bash scripts/build_and_audit.sh` to build out/opd2515-stage6b.img!")
    return 0


def cmd_import_from_esp(args: argparse.Namespace) -> int:
    sources = [bool(args.esp_dir), bool(args.esp_img), bool(args.boot_img)]
    if sum(sources) != 1:
        raise SystemExit("ERROR: Specify exactly one of --esp-dir, --esp-img, or --boot-img")

    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    local_toml = unixnu_dir / "unixnu.local.toml"

    with ExitStack() as staging:
        td_p = Path(staging.enter_context(
            tempfile.TemporaryDirectory(prefix=".opd-rt-import-", dir=runtime_dir)
        ))
        staged_gpu = td_p / "gpu.bin"
        staged_trust = td_p / "trust.bundle"
        staged_data = td_p / "data.dbr"

        if args.esp_dir:
            esp_root = args.esp_dir.expanduser().resolve()
            # Support passing either mount root (/mnt/esp) or Payloads/ directly
            candidates_base = [esp_root / "EFI/UniXNU/Payloads", esp_root / "Payloads", esp_root]
            payload_dir = next((d for d in candidates_base if d.is_dir() and any(d.glob("*.gpuaddon"))), None)
            if payload_dir is None:
                raise SystemExit(f"ERROR: Could not find Payloads/*.gpuaddon under {esp_root}")
            slot = args.slot
            prefix = f"kernel-{slot}.macho" if (payload_dir / f"kernel-{slot}.macho.gpuaddon").is_file() else "kernel.macho"
            gpu_src = payload_dir / f"{prefix}.gpuaddon"
            trust_src = payload_dir / f"{prefix}.trustcache"
            data_src = payload_dir / "scratch-data.img"
            for s in (gpu_src, trust_src, data_src):
                if not s.is_file():
                    raise SystemExit(f"ERROR: Missing required file in ESP directory: {s}")
            shutil.copy2(gpu_src, staged_gpu)
            shutil.copy2(trust_src, staged_trust)
            shutil.copy2(data_src, staged_data)
        else:
            if args.boot_img:
                boot_stage = Path(staging.enter_context(tempfile.TemporaryDirectory(prefix="opd-rt-boot-")))
                fat_img = boot_stage / "fat32.img"
                _extract_ramdisk_from_bootimg(args.boot_img.expanduser().resolve(), fat_img)
                prefixes = ("kernel.macho",)
            else:
                fat_img = args.esp_img.expanduser().resolve()
                if not fat_img.is_file():
                    raise SystemExit(f"ERROR: ESP image not found: {fat_img}")
                prefixes = (f"kernel-{args.slot}.macho", "kernel.macho")

            copied_ok = False
            for prefix in prefixes:
                want = {
                    f"EFI/UniXNU/Payloads/{prefix}.gpuaddon": staged_gpu,
                    f"EFI/UniXNU/Payloads/{prefix}.trustcache": staged_trust,
                    "EFI/UniXNU/Payloads/scratch-data.img": staged_data,
                }
                got = _extract_fat32_files(fat_img, want)
                if len(got) == 3:
                    copied_ok = True
                    break
            if not copied_ok:
                raise SystemExit("ERROR: Could not extract .gpuaddon, .trustcache, and scratch-data.img from image")

        # Validate all 3 extracted files before replacing any existing runtime payload.
        gpu_meta = validate_gpu_addon(staged_gpu)
        trust_meta = validate_trust_bundle(staged_trust)
        data_meta = validate_dbr_seed(staged_data)

        if not gpu_meta["has_native_adreno_metal"]:
            raise SystemExit("ERROR: Imported .gpuaddon does not contain NativeAdrenoMetal.bundle")

        gib = data_meta["logical_gib"]
        data_name = f"data-{gib}g.dbr" if gib else "data-custom.dbr"
        dst_gpu = runtime_dir / "opd2515-gpu-addon.bin"
        dst_trust = runtime_dir / "opd2515-owner-trust-gpu.bundle"
        dst_data = runtime_dir / data_name

        pending = [(staged_gpu, dst_gpu), (staged_trust, dst_trust), (staged_data, dst_data)]
        if local_toml.is_file():
            # Preserve a symlink to the local configuration by replacing its target.
            toml_target = local_toml.resolve()
            toml_stage = Path(staging.enter_context(
                tempfile.TemporaryDirectory(prefix=".opd-rt-config-", dir=toml_target.parent)
            )) / toml_target.name
            shutil.copy2(toml_target, toml_stage)
            update_local_toml_key(toml_stage, "gpu_addon", str(RUNTIME_REL / dst_gpu.name))
            update_local_toml_key(toml_stage, "owner_trust_cache", str(RUNTIME_REL / dst_trust.name))
            update_local_toml_key(toml_stage, "data_ramdisk", str(RUNTIME_REL / dst_data.name))
            pending.append((toml_stage, toml_target))

        # Generating or checking local root policies can fail, for example if
        # OpenSSL is unavailable. Finish that step before publishing the import.
        pmeta = ensure_root_policies(unixnu_dir)
        for src, dst in pending:
            os.replace(src, dst)

        print("SUCCESS: Imported and verified all 3 runtime payloads from your existing installation!")
        print(f"  1. {dst_gpu.name:34s} ({gpu_meta['bytes']:,} B, {gpu_meta['entry_count']} entries, sha256={gpu_meta['sha256'][:16]}...)")
        print(f"  2. {dst_trust.name:34s} ({trust_meta['bytes']:,} B, {trust_meta['module_count']} modules / {trust_meta['total_entries']} CDHashes)")
        print(f"  3. {dst_data.name:34s} ({data_meta['encoded_bytes']:,} B packed -> {gib or '?'} GiB, UUID={DEFAULT_VOLUME_UUID})")
        print(f"  4. verified-root-{OS_BUILD}           (OS/SystemOS/App signed policies, key={pmeta['trusted_key_sha256'][:16]}...)")
        print("\nNext step: run `bash scripts/build_and_audit.sh` to compile your updated boot image!")
    return 0


def cmd_build_data_seed(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    local_toml = unixnu_dir / "unixnu.local.toml"

    os_dmg = args.os_dmg
    if os_dmg is None:
        default_cache = ROOT / f".shngroot-cache/{OS_BUILD}"
        cands = sorted(default_cache.glob("*.dmg")) if default_cache.is_dir() else []
        # Prefer the ~13.5 GiB OS DMG (largest .dmg in cache dir)
        if cands:
            cands.sort(key=lambda p: p.stat().st_size, reverse=True)
            os_dmg = cands[0]
        else:
            raise SystemExit(
                f"ERROR: No decrypted OS DMG found under .shngroot-cache/{OS_BUILD}/.\n"
                f"  Run `python3 scripts/build_shngroot.py --out ./shngroot-opd2515-{OS_BUILD}.img` first,\n"
                "  or pass `--os-dmg /path/to/141-22233-021.dmg` explicitly."
            )
    os_dmg = os_dmg.expanduser().resolve()
    if not os_dmg.exists():
        raise SystemExit(f"ERROR: OS DMG not found: {os_dmg}")

    base_2g = runtime_dir / "data-ram2g.dbr"
    if args.force and base_2g.exists():
        base_2g.unlink()

    if not base_2g.is_file():
        print(f"==> [1/2] Building 2 GiB base APFS Data seed from {os_dmg.name} (requires sudo for root ownership)...")
        cmd = [
            "sudo", sys.executable,
            str(ROOT / "board/opd2515/scripts/make-opd2515-ram-data-seed.py"),
            str(os_dmg), str(base_2g),
            "--skip-setup",
            "--user", args.user,
            "--real-name", args.real_name,
            "--auto-login",
            "--volume-uuid", DEFAULT_VOLUME_UUID,
            "--unixnu", str(unixnu_dir),
        ]
        subprocess.run(cmd, check=True)
    else:
        print(f"==> [1/2] Reusing existing 2 GiB base seed: {base_2g}")

    validate_dbr_seed(base_2g)

    target_dbr = runtime_dir / f"data-{args.gib}g.dbr"
    if args.force and target_dbr.exists():
        target_dbr.unlink()
    if target_dbr.exists():
        print(f"==> [2/2] Existing {target_dbr.name} found; validating (pass --force to rebuild)...")
    else:
        print(f"==> [2/2] Growing 2 GiB base seed -> {args.gib} GiB ({target_dbr.name})...")
        subprocess.run(
            [
                sys.executable, str(ROOT / "scripts/grow_data_seed.py"),
                "--gib", str(args.gib),
                "--expected-uuid", DEFAULT_VOLUME_UUID,
                str(base_2g), str(target_dbr),
            ],
            check=True,
        )

    meta = validate_dbr_seed(target_dbr)
    if local_toml.is_file():
        update_local_toml_key(local_toml, "data_ramdisk", str(RUNTIME_REL / target_dbr.name))
    print(f"SUCCESS: {target_dbr} verified ({meta['encoded_bytes']:,} B packed -> {meta['logical_gib']} GiB, UUID={DEFAULT_VOLUME_UUID})")
    return 0


def _cdhash_from_codesign_output(text: str, what: object) -> str:
    m = re.search(r"^CDHash=([a-f0-9]{40})$", text, re.M)
    if not m:
        raise RuntimeError(f"Could not extract CDHash from codesign output for {what}")
    return m.group(1)


def _codesign_cdhash(path: Path) -> str:
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        capture_output=True, text=True, check=True,
    )
    return _cdhash_from_codesign_output(res.stderr, path)


_MACHO_MAGICS = (
    b"\xcf\xfa\xed\xfe",  # MH_MAGIC_64
    b"\xfe\xed\xfa\xcf",  # MH_CIGAM_64
    b"\xca\xfe\xba\xbe",  # FAT_MAGIC
    b"\xbe\xba\xfe\xca",  # FAT_CIGAM
)


def _extract_addon_macho_cdhashes(addon_path: Path, work_dir: Path) -> dict[str, str]:
    """Return {entry_path: cdhash} for every Mach-O binary packed in an NGPUADD2 addon.

    Ensures prebuilt shims reused from opd2515-boot-shims.bin (e.g. bootshim/apfs_boot_util,
    bin/unixnu-absentd, bin/unixnu-session-restorer) are always registered in the owner
    trustcache so AMFI never SIGKILLs mount-phase-1 at boot.
    """
    out: dict[str, str] = {}
    stage = work_dir / "addon-macho-cdhash"
    stage.mkdir(parents=True, exist_ok=True)
    for idx, (name, _, body) in enumerate(_addon_records(addon_path)):
        if len(body) >= 4 and body[:4] in _MACHO_MAGICS:
            tmp_bin = stage / f"macho_{idx}"
            tmp_bin.write_bytes(body)
            out[name] = _codesign_cdhash(tmp_bin)
    return out


GPU_METADATA = "GPUBundles/NativeAdrenoMetal.bundle/Contents/Resources/gpu-build.json"
GPU_PREFIXES = ("GPUBundles/NativeAdrenoMetal.bundle/", "Applications/Shader Cache.app/")
GPU_FILES = {"GPUBundles/NativeAdrenoMetal.publish", "GPUBundles/NativeAdrenoMetal.primelist",
             "Library/LaunchAgents/org.unixnu.ShaderCache.register.plist"}


def gpu_build_info(path: Path) -> dict:
    result: dict = {}
    for name, _, body in _addon_records(path):
        if name == GPU_METADATA:
            result = json.loads(body)
    return result


def gpu_component(path: Path) -> str:
    return gpu_build_info(path).get("component", "")


def adrenometal_identity(unixnu: Path, patch_dir: Path = adrenometal_patches.PATCH_DIR) -> dict:
    """What gpu-build.json must record for a plugin of this checkout: the UniXNU gitlink of drivers/AdrenoMetal as its
    component and, with the patches of `patch_dir` (board/opd2515/adrenometal-patches) applied
    (adrenometal_patches.check_tree refuses any other working tree), the digest of the patched sources, since the
    component does not change with them."""
    identity = {"component": subprocess.check_output(
        ["git", "-C", str(unixnu), "rev-parse", "HEAD:drivers/AdrenoMetal"], text=True).strip()}
    if adrenometal_patches.patches(patch_dir):
        checkout = unixnu / adrenometal_patches.SUBMODULE
        adrenometal_patches.check_tree(checkout, patch_dir)
        identity["metal_source_sha256"] = adrenometal_patches.source_digest(checkout)
    return identity


def matches_identity(info: dict, identity: dict) -> bool:
    return all(info.get(key) == value for key, value in identity.items())


def merge_gpu_addon(original: Path, rebuilt: Path, output: Path) -> None:
    """Keep the device's non-graphics records byte-for-byte, including its login material."""
    def graphics(name: str) -> bool:
        return name.startswith(GPU_PREFIXES) or name in GPU_FILES

    records = [raw for name, raw, _ in _addon_records(original) if not graphics(name)]
    for name, raw, _ in _addon_records(rebuilt):
        if not graphics(name):
            raise ValueError(f"Unexpected GPU package member: {name}")
        records.append(raw)
    body = b"".join(records)
    output.write_bytes(struct.pack("<8sIIQ", b"NGPUADD2", len(records), 0, len(body) + 24) + body)
    validate_gpu_addon(output)


def gpu_build_environment(environ: dict[str, str]) -> dict[str, str]:
    """The environment of the account that builds, which is root in the updater service. Raises if tools are missing."""
    env = dict(environ)
    home = Path(env.get("HOME") or Path.home())
    cargo_home = Path(env.get("CARGO_HOME") or home / ".cargo")
    env["CARGO_HOME"] = str(cargo_home)
    env["RUSTUP_HOME"] = env.get("RUSTUP_HOME") or str(home / ".rustup")
    env["PATH"] = os.pathsep.join(filter(None, (
        env.get("PATH"), str(cargo_home / "bin"), "/opt/homebrew/opt/rustup/bin",
        "/opt/homebrew/opt/bison/bin", "/opt/homebrew/bin", "/usr/local/bin",
    )))
    tools = ("rustup", "cargo", "rustc", "xcrun", "ninja", "bison", "glslangValidator",
             "glslc", "spirv-val", "llvm-as", "llvm-objcopy")
    missing = [name for name in tools if not shutil.which(name, path=env["PATH"])]
    hint = (f"GPU build account uid={os.geteuid()}, RUSTUP_HOME={env['RUSTUP_HOME']}. "
            "Install Rust 1.98.0 with rust-src for that account and select full Xcode 27 "
            "with the macOS 27 SDK. See docs/BUILD_FROM_SOURCE.md.")
    if missing:
        raise RuntimeError(f"Missing GPU tools: {', '.join(missing)}. {hint}")

    def probe(*args: str) -> str:
        result = subprocess.run(args, env=env, text=True, capture_output=True, check=False)
        if result.returncode:
            raise RuntimeError(f"{' '.join(args)}: {result.stderr.strip()}. {hint}")
        return result.stdout.strip()

    sdk = probe("xcrun", "--sdk", "macosx", "--show-sdk-version")
    if not sdk.split(".")[0].isdigit() or int(sdk.split(".")[0]) < 27:
        raise RuntimeError(f"Unsupported macOS SDK {sdk}. {hint}")
    probe("xcrun", "--find", "xcodebuild")
    probe("rustup", "which", "--toolchain", "1.98.0", "cargo")
    sysroot = Path(probe("rustc", "+1.98.0", "--print", "sysroot"))
    if not (sysroot / "lib/rustlib/src/rust/library/core/src/lib.rs").is_file():
        raise RuntimeError(f"Missing rust-src. {hint}")
    return env


def prepare_ota_gpu(unixnu: Path, board: Path, destination: Path, camera: Path | None = None) -> tuple[Path, Path]:
    """Assemble a per-build pair. A failed update must never poison the imported ESP cache."""
    runtime = unixnu / RUNTIME_REL
    addon = runtime / "opd2515-gpu-addon.bin"
    trust = runtime / "opd2515-owner-trust-gpu.bundle"
    validate_trust_bundle(trust)
    # The patches come with the source being built; scripts/ota_local_build.py has applied them.
    identity = adrenometal_identity(unixnu, board / "adrenometal-patches")
    revision = identity["component"]
    # The OPDCameras earlier builds trusted (CAMERA_TRUST_RECORD) stay trusted, like in build-gpu-and-trust.
    try:
        hashes = set(read_camera_record(runtime / CAMERA_TRUST_RECORD))
    except CameraRecordError as error:
        raise CameraRecordError(f"cannot read the trusted OPDCameras: {error}") from None
    if camera:
        hashes.add(_codesign_cdhash(camera))
    if not matches_identity(gpu_build_info(addon), identity):
        plugin = unixnu / "build/adreno-metal-plugin-macos27"
        metadata = plugin / GPU_METADATA.split("/", 1)[1]
        try:
            built = json.loads(metadata.read_bytes())
        except (FileNotFoundError, ValueError):
            built = {}
        if (not matches_identity(built, identity) or built.get("target") != "macos27"
                or not (plugin / "Shader Cache.app/Contents/MacOS/ShaderCacheRegister").is_file()):
            # UniXNU's Rust bridge builder uses hashlib.file_digest (Python 3.11+).
            env = gpu_build_environment(dict(os.environ))
            python = sys.executable
            if sys.version_info < (3, 11):
                candidates = ("python3.12", "python3.13", "python3.14", "python3.11", "python3.15")
                python = next((path for name in candidates if (path := shutil.which(name, path=env["PATH"]))), None)
                if not python:
                    raise RuntimeError("AdrenoMetal rebuild requires Python 3.11+ (see docs/BUILD_FROM_SOURCE.md)")
            print(f"Building AdrenoMetal {revision} for macos27", flush=True)
            subprocess.run([python, "-c",
                            "import runpy; runpy.run_path('scripts/build-boot-runtime.py')['build_plugin']('macos27')"],
                           cwd=unixnu, env=env, check=True)
        built = json.loads(metadata.read_bytes())
        if not matches_identity(built, identity) or built.get("target") != "macos27":
            raise RuntimeError("AdrenoMetal build does not match the UniXNU gitlink and board/opd2515/adrenometal-patches")
        for bundle in ("NativeAdrenoMetal.bundle", "Shader Cache.app"):
            root = plugin / bundle
            subprocess.run(["codesign", "--verify", "--deep", "--strict", str(root)], check=True)
        fresh = destination / "graphics.bin"
        subprocess.run([sys.executable, str(unixnu / "scripts/make-gpu-addon.py"),
                        "--prefix", "GPUBundles", "--publish", "--no-daemon",
                        "--prime-list", str(board / "configs/NativeAdrenoMetal.primelist"), str(fresh)],
                       env=dict(os.environ, ADRENO_PLUGIN_DIR=str(plugin)), check=True)
        merged = destination / addon.name
        merge_gpu_addon(addon, fresh, merged)
        addon = merged
        if not matches_identity(gpu_build_info(addon), identity):
            raise RuntimeError("Packed GPU revision mismatch")
    # The AutoLogin changes of a build, made on a copy: the imported addon stays as it is.
    patched = destination / ("autologin-" + addon.name)
    changed, problems = patch_autologin(addon, patched)
    for problem in problems:
        print(f"WARNING: {problem}", file=sys.stderr)
    if changed:
        addon = patched
    # AMFI ends a boot helper whose hash is not in the trust cache, so every program of the final addon is registered.
    hashes.update(_extract_addon_macho_cdhashes(addon, destination).values())
    if hashes:
        combined = destination / trust.name
        subprocess.run([sys.executable, str(unixnu / "scripts/trust-append-module.py"),
                        str(trust), str(combined), *sorted(hashes)], check=True)
        validate_trust_bundle(combined)
        trust = combined
    return addon, trust


def _systemextension_executable(sysex: Path) -> Path | None:
    """The Mach-O executable of an OPDCamera.systemextension bundle (CFBundleExecutable, else OPDCamera)."""
    exec_name = "OPDCamera"
    info_plist = sysex / "Contents/Info.plist"
    if info_plist.is_file():
        try:
            pl = plistlib.loads(info_plist.read_bytes())
            cf_exec = pl.get("CFBundleExecutable")
            if isinstance(cf_exec, str) and cf_exec and "/" not in cf_exec and "\\" not in cf_exec and cf_exec not in (".", ".."):
                exec_name = cf_exec
        except Exception:
            pass
    cand = sysex / "Contents/MacOS" / exec_name
    return cand if cand.is_file() else None


def _find_opd_camera_binary(cam_dir: Path) -> Path | None:
    """Locate the OPDCamera.systemextension Mach-O executable inside an extracted OPDCamera-kit."""
    for sysex in sorted(cam_dir.rglob("OPDCamera.systemextension")):
        if sysex.is_dir() and (cand := _systemextension_executable(sysex)):
            return cand
    for name in ("OPDCamera", "OPDCameraExtension"):
        for ext_bin in sorted(cam_dir.rglob(name)):
            if ext_bin.is_file() and ext_bin.parent.name == "MacOS":
                return ext_bin
    return None


def opd_camera_executable(path: Path) -> Path | None:
    """The OPDCamera executable a path names: the file itself, the executable of that .systemextension bundle, or the
    one inside an extracted OPDCamera-kit."""
    if path.is_file():
        return path
    if path.suffix == ".systemextension":
        return _systemextension_executable(path)
    return _find_opd_camera_binary(path) if path.is_dir() else None


def _fetch_ipsw_trustcaches(ipsw_spec: str, cache_dir: Path) -> list[Path]:
    """Extract the 3 official Apple 26C5035r trustcache IM4Ps (local IPSW or HTTP Range)."""
    spec = importlib.util.spec_from_file_location("build_shngroot", ROOT / "scripts/build_shngroot.py")
    assert spec and spec.loader
    shng = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(shng)

    cache_dir.mkdir(parents=True, exist_ok=True)
    stream, zf, is_remote = shng.open_ipsw(ipsw_spec)
    paths: list[Path] = []
    try:
        identity = shng.find_build_identity(zf)
        manifest = identity["Manifest"]
        for comp, _expected_sha in PINNED_IPSW_TRUSTCACHES:
            tc_comp = "StaticTrustCache" if comp == "OS" else f"{comp}TrustCache"
            if tc_comp in manifest:
                mpath = manifest[tc_comp]["Info"]["Path"]
            else:
                base_path = manifest[comp]["Info"]["Path"]
                mpath = f"Firmware/{base_path}.trustcache"
                if mpath not in zf.namelist():
                    alt = f"{base_path}.trustcache"
                    mpath = alt if alt in zf.namelist() else mpath
            extracted = shng.extract_ipsw_member(zf, stream, is_remote, mpath, cache_dir, 4)
            paths.append(extracted)
    finally:
        zf.close()
        stream.close()
    return paths


def cmd_build_gpu_and_trust(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    plugin_dir = unixnu_dir / "build/adreno-metal-plugin-macos27"
    local_toml = unixnu_dir / "unixnu.local.toml"

    # 1. Ensure NativeAdrenoMetal.bundle + Shader Cache.app exist (or build them if requested), from the gitlink with
    #    board/opd2515/adrenometal-patches applied
    try:
        identity = adrenometal_identity(unixnu_dir)
    except (adrenometal_patches.PatchStateError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"ERROR: AdrenoMetal checkout: {error}")
    bundle_exe = plugin_dir / "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
    if args.build_plugin or not bundle_exe.is_file():
        if not args.build_plugin:
            raise SystemExit(
                f"ERROR: Built NativeAdrenoMetal plugin not found at {bundle_exe}.\n"
                "  Re-run with `--build-plugin` (requires Mesa/Turnip + Rust nightly + glslang + bison),\n"
                "  or if you already have a working v0.1.0-v0.4.0 installation, use the 3-second fast path:\n"
                "    python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img <unixnu_esp-backup.img>"
            )
        print("==> [1/5] Bootstrapping Mesa/Turnip/metal2vulkan & building NativeAdrenoMetal plugin for macos27...")
        bbr_path = unixnu_dir / "scripts/build-boot-runtime.py"
        if bbr_path.is_file():
            bbr_spec = importlib.util.spec_from_file_location("unixnu_build_boot_runtime", bbr_path)
            assert bbr_spec and bbr_spec.loader
            bbr_mod = importlib.util.module_from_spec(bbr_spec)
            bbr_spec.loader.exec_module(bbr_mod)
            bbr_mod.build_plugin("macos27")
        else:
            turnip_lib = unixnu_dir / "build/mesa-tu-macos27/src/freedreno/vulkan/libvulkan_freedreno.dylib"
            if not turnip_lib.is_file() or args.force:
                subprocess.run([sys.executable, str(unixnu_dir / "scripts/build-turnip-darwin.py"), "--target", "macos27"], check=True)
            subprocess.run([sys.executable, str(unixnu_dir / "scripts/build-adreno-metal-plugin.py"), "--target", "macos27", "--no-replay"], check=True)

    metadata = plugin_dir / GPU_METADATA.split("/", 1)[1]
    built = json.loads(metadata.read_text(encoding="utf-8")) if metadata.is_file() else {}
    if not matches_identity(built, identity):
        raise SystemExit(f"ERROR: {plugin_dir} was built from other AdrenoMetal sources than the UniXNU gitlink with "
                         "board/opd2515/adrenometal-patches; re-run with --build-plugin.")
    trust_json = plugin_dir / "trust.json"
    if not trust_json.is_file():
        raise SystemExit(f"ERROR: Missing {trust_json}; rebuild NativeAdrenoMetal plugin first.")
    plugin_trust = json.loads(trust_json.read_text(encoding="utf-8"))

    with tempfile.TemporaryDirectory(prefix="opd-rt-gpu-") as td:
        td_p = Path(td)

        # 2. Build base GPU addon (NativeAdrenoMetal + Shader Cache + primelist)
        print("==> [2/5] Packing base GPU addon (NativeAdrenoMetal + Shader Cache + primelist)...")
        base_addon = td_p / "gpu-base.bin"
        env = dict(os.environ, ADRENO_PLUGIN_DIR=str(plugin_dir))
        subprocess.run(
            [
                sys.executable, str(unixnu_dir / "scripts/make-gpu-addon.py"),
                "--prefix", "GPUBundles", "--publish", "--no-daemon",
                "--prime-list", str(ROOT / "board/opd2515/configs/NativeAdrenoMetal.primelist"),
                str(base_addon),
            ],
            env=env, check=True,
        )

        # 3. Compile & 4K-sign BlueTool (and apfs_boot_util shim when not pre-staged)
        print("==> [3/5] Compiling & 4K-signing BlueTool (and apfs_boot_util boot shim)...")
        bt_stage = td_p / "bluetool-stage"
        bt_stage.mkdir()
        bt_bin = bt_stage / "BlueTool"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        subprocess.run(
            [
                "xcrun", "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
                "-O2", "-Wall", "-Wextra",
                str(ROOT / "board/opd2515/tools/BlueTool.c"),
                "-o", str(bt_bin),
            ],
            check=True,
        )
        subprocess.run(
            [
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "com.apple.BlueTool",
                "--entitlements", str(ROOT / "board/opd2515/tools/BlueTool.entitlements.plist"),
                str(bt_bin),
            ],
            check=True,
        )
        bluetool_cdhash = _codesign_cdhash(bt_bin)

        boot_shim_cdhash: str | None = None
        boot_shims = runtime_dir / "opd2515-boot-shims.bin"
        boot_shim_src = unixnu_dir / "scripts/macos-boot-shims/apfs_boot_util.c"
        if not boot_shims.is_file() and boot_shim_src.is_file():
            bs_stage = td_p / "bootshim-stage"
            bs_stage.mkdir()
            bs_bin = bs_stage / "apfs_boot_util"
            subprocess.run(
                [
                    "xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
                    "-isysroot", sdk, "-O2", "-Wall", "-Werror",
                    str(boot_shim_src), "-o", str(bs_bin),
                ],
                check=True,
            )
            subprocess.run(
                [
                    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                    "--identifier", "org.unixnu.apfs_boot_util",
                    str(bs_bin),
                ],
                check=True,
            )
            boot_shim_cdhash = _codesign_cdhash(bs_bin)
            empty_addon = td_p / "boot-shims-empty.bin"
            empty_addon.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", 0, 0, 24))
            built_shims = td_p / "opd2515-boot-shims.bin"
            subprocess.run(
                [
                    sys.executable, str(unixnu_dir / "scripts/addon-add-dir.py"),
                    str(empty_addon), str(built_shims),
                    "bootshim", str(bs_stage),
                ],
                check=True,
            )
            boot_shims = built_shims

        with_bt_addon = td_p / "gpu-with-bt.bin"
        add_args = [
            sys.executable, str(unixnu_dir / "scripts/addon-add-dir.py"),
            str(base_addon), str(with_bt_addon),
            "sbin", str(bt_stage),
        ]
        if boot_shims.is_file():
            add_args.extend(["--addon", str(boot_shims)])
        subprocess.run(add_args, check=True)

        # 4. Add AutoLogin daemon for user:password
        print(f"==> [4/5] Adding AutoLogin addon for user '{args.user.split(':', 1)[0]}'...")
        final_addon_tmp = td_p / "opd2515-gpu-addon.bin"
        user_name, user_pw = args.user.split(":", 1)
        subprocess.run(
            [
                sys.executable, str(unixnu_dir / "scripts/make-macos-autologin-addon.py"),
                str(with_bt_addon), str(final_addon_tmp),
                "--user", user_name, "--password-stdin",
            ],
            input=user_pw + "\n", text=True, check=True,
        )
        problems = patch_autologin(final_addon_tmp)[1]
        if problems:
            raise ValueError("\n".join(problems))

        # 5. Fetch Apple 26C5035r IPSW trustcaches & append owner CDHashes
        print(f"==> [5/5] Fetching official Apple {OS_BUILD} IPSW trustcaches & building owner trust bundle...")
        tc_cache = ROOT / f".shngroot-cache/{OS_BUILD}/trustcache"
        tc_files = _fetch_ipsw_trustcaches(args.ipsw, tc_cache)
        ipsw_bundle = runtime_dir / f"macos-{OS_BUILD}.trustcache.bundle"
        subprocess.run(
            [sys.executable, str(unixnu_dir / "scripts/bundle-ipsw-trust.py"), str(ipsw_bundle), *[str(p) for p in tc_files]],
            check=True,
        )

        cdhashes: list[str] = [
            plugin_trust["cdhash"],
            plugin_trust["turnip_cdhash"],
            bluetool_cdhash,
        ]
        if boot_shim_cdhash:
            cdhashes.append(boot_shim_cdhash)
        for sc_name in ("ShaderCache", "ShaderCacheRegister", "ShaderCacheWorker"):
            sc_bin = plugin_dir / "Shader Cache.app/Contents/MacOS" / sc_name
            if sc_bin.is_file():
                cdhashes.append(_codesign_cdhash(sc_bin))
        # Always include every Mach-O inside the final NGPUADD2 payload (covers prebuilt
        # opd2515-boot-shims.bin binaries such as bootshim/apfs_boot_util, bin/unixnu-absentd,
        # and bin/unixnu-session-restorer even when boot_shims already exists on disk).
        addon_macho_hashes = _extract_addon_macho_cdhashes(final_addon_tmp, td_p)
        for entry_name, entry_hash in addon_macho_hashes.items():
            cdhashes.append(entry_hash)

        # OPDCamera.systemextension: the CDHash of releases/companion/OPDCamera-kit.tar.zst, those of --camera-cdhash, and
        # those earlier builds trusted (CAMERA_TRUST_RECORD).
        camera_record = runtime_dir / CAMERA_TRUST_RECORD
        kit_camera: str | None = None
        cam_tar = ROOT / "releases/companion/OPDCamera-kit.tar.zst"
        if cam_tar.is_file() and shutil.which("zstd"):
            cam_dir = td_p / "opdcam"
            cam_dir.mkdir()
            with subprocess.Popen(["zstd", "-dc", str(cam_tar)], stdout=subprocess.PIPE) as p1:
                try:
                    subprocess.run(["tar", "-xf", "-", "-C", str(cam_dir)], stdin=p1.stdout, check=True)
                finally:
                    if p1.stdout:
                        p1.stdout.close()
                if p1.wait() != 0:
                    raise RuntimeError(f"zstd decompression failed for {cam_tar}")
            cam_bin = _find_opd_camera_binary(cam_dir)
            if cam_bin is not None:
                kit_camera = _codesign_cdhash(cam_bin)
                print(f"  OPDCamera {kit_camera} from {cam_tar.name}")
            else:
                print(
                    f"WARNING: OPDCamera executable not found inside {cam_tar}; skipping camera CDHash",
                    file=sys.stderr,
                )

        try:
            camera_hashes = camera_cdhashes(camera_record, kit_camera, args.camera_cdhash, args.forget_camera_cdhash)
            recorded = set(read_camera_record(camera_record))
        except ValueError as error:
            raise SystemExit(f"ERROR: {error}")
        for value in sorted(recorded & camera_hashes - {kit_camera}):
            print(f"  OPDCamera {value} kept from {camera_record.name}")
        for value in sorted({value.lower() for value in args.forget_camera_cdhash}):
            if value == kit_camera:
                print(f"  OPDCamera {value} is the camera of {cam_tar.name}; it stays trusted and recorded")
            elif value in recorded:
                print(f"  OPDCamera {value} forgotten: no longer trusted or recorded")
            else:
                print(f"WARNING: --forget-camera-cdhash {value} is not in {camera_record.name}", file=sys.stderr)
        cdhashes.extend(camera_hashes)

        for extra in args.extra_cdhash:
            cdhashes.append(extra.lower())

        final_trust_tmp = td_p / "opd2515-owner-trust-gpu.bundle"
        subprocess.run(
            [sys.executable, str(unixnu_dir / "scripts/trust-append-module.py"), str(ipsw_bundle), str(final_trust_tmp), *sorted(set(cdhashes))],
            check=True,
        )

        gpu_meta = validate_gpu_addon(final_addon_tmp)
        trust_meta = validate_trust_bundle(final_trust_tmp)

        dst_gpu = runtime_dir / "opd2515-gpu-addon.bin"
        dst_trust = runtime_dir / "opd2515-owner-trust-gpu.bundle"
        shutil.copy2(final_addon_tmp, dst_gpu.with_suffix(".bin.tmp"))
        os.replace(dst_gpu.with_suffix(".bin.tmp"), dst_gpu)
        shutil.copy2(final_trust_tmp, dst_trust.with_suffix(".bundle.tmp"))
        os.replace(dst_trust.with_suffix(".bundle.tmp"), dst_trust)
        write_camera_record(camera_record, camera_hashes)

        if local_toml.is_file():
            update_local_toml_key(local_toml, "gpu_addon", str(RUNTIME_REL / dst_gpu.name))
            update_local_toml_key(local_toml, "owner_trust_cache", str(RUNTIME_REL / dst_trust.name))

        pmeta = ensure_root_policies(unixnu_dir)

        print(f"SUCCESS: Built {dst_gpu.name} ({gpu_meta['bytes']:,} B, {gpu_meta['entry_count']} entries)")
        print(f"SUCCESS: Built {dst_trust.name} ({trust_meta['bytes']:,} B, {trust_meta['module_count']} modules / {trust_meta['total_entries']} CDHashes)")
        print(f"SUCCESS: VerifiedRoot policies ready at verified-root-{OS_BUILD} (key={pmeta['trusted_key_sha256'][:16]}...)")
    return 0


def cmd_patch_autologin(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    rel = parse_unixnu_local_toml(unixnu_dir / "unixnu.local.toml").get("gpu_addon")
    addon = unixnu_dir / (rel or RUNTIME_REL / "opd2515-gpu-addon.bin")
    if not addon.is_file():
        return 0  # the payload build reports a missing addon
    changed, problems = patch_autologin(addon)
    for problem in problems:
        print(f"WARNING: {problem}", file=sys.stderr)
    if changed:
        print(f"{addon.name}: AutoLogin keeps a changed login password and the sleep times of System Settings")
    return 0


def _trust_modules(bundle: Path) -> list[bytes]:
    data = bundle.read_bytes()
    count = struct.unpack_from("<I", data)[0]
    starts = [*struct.unpack_from(f"<{count}I", data, 4), len(data)]
    return [data[a:b] for a, b in zip(starts, starts[1:])]


def trust_bundle_cdhashes(bundle: Path) -> set[str]:
    """Every CDHash of a trust bundle, all modules, as lowercase hex."""
    validate_trust_bundle(bundle)
    hashes: set[str] = set()
    for module in _trust_modules(bundle):
        entries = struct.unpack_from("<I", module, 20)[0]
        hashes.update(module[24 + 24 * i: 44 + 24 * i].hex() for i in range(entries))
    return hashes


# Next to opd2515-owner-trust-gpu.bundle: the OPDCamera CDHashes build-gpu-and-trust has put into the owner module, one per
# line. Each build keeps them, because the camera installed on the tablet is whatever build was installed there, not
# necessarily the one in releases/companion/OPDCamera-kit.tar.zst, and AMFI refuses to start an OPDCamera (restricted
# entitlements) whose CDHash the trust cache does not hold. The kit's camera is recorded too: after the kit moves on, a
# tablet that has not reinstalled OPDCamera still runs it. --forget-camera-cdhash removes one.
CAMERA_TRUST_RECORD = "opd2515-owner-trust-gpu.camera"
# OPDCamera-kit's install.sh puts the extension in the Library of the user who runs it.
TABLET_USERS = "/Users"
CAMERA_IN_HOME = "Library/OPDCamera/OPDCamera.systemextension/Contents/MacOS/OPDCamera"
CAMERA_ON_TABLET = f"{TABLET_USERS}/*/{CAMERA_IN_HOME}"
_CDHASH_RE = re.compile(r"^[0-9a-f]{40}$")


class CameraRecordError(ValueError):
    pass


def read_camera_record(path: Path) -> list[str]:
    if not path.is_file():
        return []
    hashes = []
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        value = line.strip().lower()
        if not value or value.startswith("#"):
            continue
        if not _CDHASH_RE.match(value):
            raise CameraRecordError(f"{path}:{number}: not a 40-hex CDHash: {line!r} (fix or delete that line)")
        hashes.append(value)
    return hashes


def write_camera_record(path: Path, hashes: set[str]) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text("".join(f"{value}\n" for value in sorted(hashes)), encoding="utf-8")
    os.replace(tmp, path)


def camera_cdhashes(record: Path, kit_camera: str | None, given: list[str], forget: list[str] = ()) -> set[str]:
    """The OPDCamera CDHashes a new owner module trusts: those the record keeps and the given ones, less the forgotten
    ones, plus the kit's (always trusted)."""
    added = {value.lower() for value in given}
    forgotten = {value.lower() for value in forget}
    for value in added | forgotten:
        if not _CDHASH_RE.match(value):
            raise ValueError(f"camera CDHash {value}: not 40-hex")
    hashes = (set(read_camera_record(record)) | added) - forgotten
    if kit_camera:
        hashes.add(kit_camera.lower())
    return hashes


# check-camera's exit status: 1 when a camera is not in the trust bundle (scripts/deploy_esp_kernel.sh stops), 3 when a
# camera's signature could not be read (tablet unreachable over ssh, no OPDCamera installed, codesign failed; deploy warns
# and goes on), 4 when the check itself could not run (trust bundle missing or invalid, bad --cdhash; deploy stops).
CHECK_CAMERA_UNREADABLE = 3
CHECK_CAMERA_ERROR = 4
SSH_TIMEOUT_S = 60


class CameraUnreadable(Exception):
    pass


def _tablet_camera_cdhashes(host: str) -> tuple[list[tuple[str, str]], list[str]]:
    """The OPDCameras installed in any user's Library on the tablet, over ssh: ([(source, cdhash)], [unreadable])."""
    script = (f'found=0; for f in {CAMERA_ON_TABLET}; do [ -f "$f" ] || continue; found=1; echo "@@camera $f"; '
              '/usr/bin/codesign --display --verbose=4 "$f" 2>&1 || echo "@@unreadable"; done; '
              '[ "$found" = 1 ] || echo "@@none"')
    try:
        res = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=5",
             "-o", "ServerAliveCountMax=3", host, f"/bin/sh -c {shlex.quote(script)}"],
            capture_output=True, text=True, check=False, timeout=SSH_TIMEOUT_S,
        )
    except subprocess.TimeoutExpired:
        raise CameraUnreadable(f"ssh {host} did not finish within {SSH_TIMEOUT_S} s") from None
    except OSError as error:
        raise CameraUnreadable(f"cannot run ssh: {error}") from None
    detail = res.stderr.strip().splitlines()[-1] if res.stderr.strip() else f"exit status {res.returncode}"
    if res.returncode == 255:
        raise CameraUnreadable(f"cannot reach {host} over ssh: {detail}")
    if res.returncode:
        raise CameraUnreadable(f"listing the OPDCameras on {host} failed: {detail}")
    if re.search(r"^@@none$", res.stdout, re.M):
        raise CameraUnreadable(f"no OPDCamera installed on {host} ({CAMERA_ON_TABLET}; "
                               "other users' Libraries are readable only by root)")
    parts = re.split(r"^@@camera (.+)$", res.stdout, flags=re.M)
    cameras: list[tuple[str, str]] = []
    unreadable: list[str] = []
    for path, body in zip(parts[1::2], parts[2::2]):
        lines = [line for line in body.strip().splitlines() if not line.startswith("@@")]
        try:
            if re.search(r"^@@unreadable$", body, re.M):
                raise RuntimeError(lines[-1] if lines else "codesign failed")
            cameras.append((f"{host}:{path}", _cdhash_from_codesign_output(body, f"{host}:{path}")))
        except RuntimeError as error:
            unreadable.append(f"codesign on {host} cannot read {path}: {error}")
    if not cameras and not unreadable:
        raise CameraUnreadable(f"unexpected output listing the OPDCameras on {host}: {res.stdout.strip()[:200]!r}")
    return cameras, unreadable


def _local_camera_cdhash(path: Path) -> tuple[str, Path]:
    binary = opd_camera_executable(path)
    if binary is None:
        raise CameraUnreadable(f"no OPDCamera executable in {path}")
    try:
        return _codesign_cdhash(binary), binary
    except subprocess.CalledProcessError as error:
        raise CameraUnreadable(f"codesign cannot read {binary}: {(error.stderr or '').strip() or error}") from None
    except (OSError, RuntimeError) as error:
        raise CameraUnreadable(f"{binary}: {error}") from None


def cmd_check_camera(args: argparse.Namespace) -> int:
    trust = args.trust or args.unixnu.resolve() / RUNTIME_REL / "opd2515-owner-trust-gpu.bundle"
    unreadable: list[str] = []
    try:
        if args.cdhash:
            if not _CDHASH_RE.match(args.cdhash.lower()):
                print(f"ERROR: check-camera: --cdhash {args.cdhash}: not a 40-hex CDHash", file=sys.stderr)
                return CHECK_CAMERA_ERROR
            cameras = [("--cdhash", args.cdhash.lower())]
        elif args.binary:
            cdhash, binary = _local_camera_cdhash(args.binary)
            cameras = [(str(binary), cdhash)]
        else:
            cameras, unreadable = _tablet_camera_cdhashes(args.pad)
    except CameraUnreadable as error:
        print(f"ERROR: check-camera: {error}", file=sys.stderr)
        return CHECK_CAMERA_UNREADABLE
    try:
        trusted = trust_bundle_cdhashes(trust)
    except (OSError, ValueError, struct.error) as error:
        print(f"ERROR: check-camera: cannot read the trust bundle {trust}: {error}", file=sys.stderr)
        return CHECK_CAMERA_ERROR
    missing = [(source, cdhash) for source, cdhash in cameras if cdhash not in trusted]
    for source, cdhash in cameras:
        if cdhash in trusted:
            print(f"PASS: OPDCamera {cdhash} ({source}) is in {trust}")
    for source, cdhash in missing:
        print(f"FAIL: OPDCamera {cdhash} ({source}) is not in {trust}; AMFI will refuse to start it (OS_REASON_EXEC).\n"
              "  Install the OPDCamera of releases/companion/OPDCamera-kit.tar.zst (its install.sh), or rebuild the trust "
              f"bundle with `build-gpu-and-trust --camera-cdhash {cdhash}`.", file=sys.stderr)
    for message in unreadable:
        print(f"ERROR: check-camera: {message}", file=sys.stderr)
    if missing:
        return 1
    return CHECK_CAMERA_UNREADABLE if unreadable else 0


def cmd_switch_os(args: argparse.Namespace) -> int:
    """Point unixnu.local.toml at the inputs of OPD_OS_BUILD, made from those of the other build when they are missing.

    The GPU addon and the data seed do not depend on the build. The trust bundle gets the build's own three Apple modules;
    the owner modules after them are taken over.
    """
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    trust = runtime_dir / "opd2515-owner-trust-gpu.bundle"
    if args.from_runtime and args.from_runtime.resolve() != runtime_dir:
        source = args.from_runtime.resolve()
        validate_trust_bundle(source / trust.name)
        owner = _trust_modules(source / trust.name)[len(PINNED_IPSW_TRUSTCACHES):]
        if not owner:
            raise SystemExit(f"ERROR: {source / trust.name} has no owner module after the Apple ones")
        runtime_dir.mkdir(parents=True, exist_ok=True)
        ipsw_bundle = runtime_dir / f"macos-{OS_BUILD}.trustcache.bundle"
        files = _fetch_ipsw_trustcaches(args.ipsw, ROOT / f".shngroot-cache/{OS_BUILD}/trustcache")
        subprocess.run([sys.executable, str(unixnu_dir / "scripts/bundle-ipsw-trust.py"), str(ipsw_bundle), *map(str, files)],
                       check=True)
        apple = _trust_modules(ipsw_bundle)
        if len(apple) != len(PINNED_IPSW_TRUSTCACHES):
            raise SystemExit(f"ERROR: {ipsw_bundle} has {len(apple)} trust caches, {OS_BUILD} has {len(PINNED_IPSW_TRUSTCACHES)}")
        for (name, pin), module in zip(PINNED_IPSW_TRUSTCACHES, apple):
            if hashlib.sha256(module).hexdigest() != pin:
                raise SystemExit(f"ERROR: the {name} trust cache is not that of {OS_BUILD}")
        modules = apple + owner
        offsets, at = [], 4 + 4 * len(modules)
        for module in modules:
            offsets.append(at)
            at += len(module)
        for path in sorted(source.iterdir()):
            # CAMERA_TRUST_RECORD goes with the owner modules that hold its cameras.
            if path.name in ("opd2515-gpu-addon.bin", "opd2515-boot-shims.bin", "NativeAdrenoMetal.primelist",
                             CAMERA_TRUST_RECORD) or path.suffix == ".dbr":
                shutil.copy2(path, runtime_dir / path.name)
        trust.write_bytes(struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules))
    meta = validate_trust_bundle(trust)
    seeds = sorted(runtime_dir.glob("data-*g.dbr"), key=lambda p: p.stat().st_size)
    ensure_root_policies(unixnu_dir)
    local_toml = unixnu_dir / "unixnu.local.toml"
    for key, path in (("gpu_addon", runtime_dir / "opd2515-gpu-addon.bin"), ("owner_trust_cache", trust),
                      ("data_ramdisk", runtime_dir / "data-306g.dbr" if seeds and (runtime_dir / "data-306g.dbr").is_file()
                       else seeds[-1] if seeds else None)):
        if path is None or not path.is_file():
            raise SystemExit(f"ERROR: no input for {key} in {runtime_dir}")
        update_local_toml_key(local_toml, key, str(RUNTIME_REL / path.name))
    print(f"SUCCESS: {local_toml.name} uses the {OS_BUILD} inputs ({meta['module_count']} trust modules, "
          f"{meta['total_entries']} CDHashes)")
    return 0


def cmd_build_root_policies(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    pmeta = ensure_root_policies(unixnu_dir, force=args.force)
    print(
        f"SUCCESS: VerifiedRoot policies ready at {pmeta['path']} "
        f"(content={pmeta['root_content_sha256'][:16]}..., key={pmeta['trusted_key_sha256'][:16]}...)"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--unixnu", type=Path, default=DEFAULT_UNIXNU, help="Path to work/UniXNU checkout")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("check", help="Read-only check of runtime/ payloads, unixnu.local.toml, and inputs/ firmware")

    p_imp = sub.add_parser("import-from-esp", help="Import & verify all 3 runtime/ payloads from your existing ESP/boot.img")
    p_imp.add_argument("--esp-dir", type=Path, default=None, help="Mounted p17 unixnu_esp directory (or Payloads/ directory)")
    p_imp.add_argument("--esp-img", type=Path, default=None, help="Backup 512 MiB FAT32 unixnu_esp image")
    p_imp.add_argument("--boot-img", type=Path, default=None, help="Existing local opd2515 boot.img (or .img.zst)")
    p_imp.add_argument("--slot", choices=("stable", "next"), default="stable", help="ESP slot to import from (default: stable)")

    p_data = sub.add_parser("build-data-seed", help="Build data-ram2g.dbr and data-<N>g.dbr from local decrypted OS DMG")
    p_data.add_argument("--os-dmg", type=Path, default=None, help="Decrypted macOS 27.3 OS DMG (default: auto-find in .shngroot-cache/26C5035r/)")
    p_data.add_argument("--gib", type=int, default=306, help="Target Data volume size in GiB (512GB: 306; 256GB: 128 or 96)")
    p_data.add_argument("--user", default="macos:macos", help="Initial admin user:password (default: macos:macos)")
    p_data.add_argument("--real-name", default="macOS", help="Initial user display name")
    p_data.add_argument("--force", action="store_true", help="Overwrite existing .dbr files")

    ota = sub.add_parser("ota-gpu", help="Stage the pinned GPU addon and paired trust cache for one OTA build")
    ota.add_argument("--stage", required=True, type=Path)
    ota.add_argument("--board", required=True, type=Path)
    ota.add_argument("--camera-kit", type=Path)

    p_gpu = sub.add_parser("build-gpu-and-trust", help="Assemble opd2515-gpu-addon.bin + opd2515-owner-trust-gpu.bundle")
    p_gpu.add_argument("--ipsw", default=DEFAULT_IPSW_URL, help="Local path or Apple CDN HTTPS URL to 26C5035r IPSW")
    p_gpu.add_argument("--build-plugin", action="store_true", help="Build Turnip + NativeAdrenoMetal plugin first if missing")
    p_gpu.add_argument("--user", default="macos:macos", help="AutoLogin user:password (default: macos:macos)")
    p_gpu.add_argument("--extra-cdhash", action="append", default=[], help="Additional 40-hex CDHash to append to owner trust module")
    p_gpu.add_argument("--camera-cdhash", action="append", default=[],
                       help=f"40-hex CDHash of an installed OPDCamera; trusted by this and later builds ({CAMERA_TRUST_RECORD})")
    p_gpu.add_argument("--forget-camera-cdhash", action="append", default=[],
                       help=f"40-hex CDHash to remove from {CAMERA_TRUST_RECORD}; this and later builds no longer trust it "
                            "(the camera of OPDCamera-kit.tar.zst stays trusted)")
    p_gpu.add_argument("--force", action="store_true", help="Rebuild Turnip even if dylib exists")

    p_cam = sub.add_parser("check-camera", help="Read-only: is an OPDCamera build's CDHash in the owner trust bundle?")
    p_cam.add_argument("--trust", type=Path, help="Trust bundle (default: runtime/opd2515-owner-trust-gpu.bundle)")
    cam_source = p_cam.add_mutually_exclusive_group(required=True)
    cam_source.add_argument("--pad", metavar="SSH_HOST", help=f"Read every {CAMERA_ON_TABLET} on the tablet over ssh")
    cam_source.add_argument("--binary", type=Path, help="OPDCamera executable, OPDCamera.systemextension, or an extracted kit")
    cam_source.add_argument("--cdhash", help="40-hex CDHash")

    p_rp = sub.add_parser("build-root-policies", help="Generate & verify local RSA-3072 VerifiedRoot policies (verified-root-26C5035r)")
    p_rp.add_argument("--force", action="store_true", help="Regenerate owner RSA-3072 key and policies even if valid")

    p_sw = sub.add_parser("switch-os", help="Use the inputs of OPD_OS_BUILD, made from the runtime directory of another build")
    p_sw.add_argument("--from-runtime", type=Path, default=None, help="Runtime directory of the other build (first time only)")
    p_sw.add_argument("--ipsw", default=DEFAULT_IPSW_URL, help="Local path to the Restore IPSW of OPD_OS_BUILD")

    sub.add_parser("patch-autologin",
                   help="Make AutoLogin in the configured GPU addon keep a changed login password and the sleep times")

    args = ap.parse_args()
    if args.cmd == "patch-autologin":
        return cmd_patch_autologin(args)
    if args.cmd == "ota-gpu":
        args.stage.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.stage) as td:
            work = Path(td)
            camera = None
            if args.camera_kit:
                subprocess.run(["/usr/bin/tar", "-xf", str(args.camera_kit), "-C", td,
                                "OPDCamera.systemextension"], check=True)
                extension = work / "OPDCamera.systemextension"
                subprocess.run(["codesign", "--verify", "--strict", str(extension)], check=True)
                camera = extension / "Contents/MacOS/OPDCamera"
            try:
                addon, trust = prepare_ota_gpu(args.unixnu.resolve(), args.board.resolve(), work, camera)
            except adrenometal_patches.PatchStateError as error:
                raise SystemExit(f"ERROR: AdrenoMetal checkout does not match {args.board.resolve() / 'adrenometal-patches'}: "
                                 f"{error}")
            except CameraRecordError as error:
                print(f"ERROR: ota-gpu: {error}", file=sys.stderr)
                return 1
            shutil.copyfile(addon, args.stage / "gpu.bin")
            shutil.copyfile(trust, args.stage / "trust.bundle")
        return 0
    if args.cmd == "check":
        return cmd_check(args)
    if args.cmd == "switch-os":
        return cmd_switch_os(args)
    if args.cmd == "import-from-esp":
        return cmd_import_from_esp(args)
    if args.cmd == "build-data-seed":
        return cmd_build_data_seed(args)
    if args.cmd == "build-gpu-and-trust":
        return cmd_build_gpu_and_trust(args)
    if args.cmd == "build-root-policies":
        return cmd_build_root_policies(args)
    if args.cmd == "check-camera":
        return cmd_check_camera(args)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
