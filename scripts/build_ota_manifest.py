#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Build & Ed25519-sign compliant OTA releases for OPPO Pad Mini (OPD2515).

Compliant public GitHub Releases modes (ZERO proprietary Apple/Qualcomm/GPLv2-linked binaries):
  - `--mode oss-only` (default): distributes ONLY open-source UEFI loaders (UniXNU.efi,
    DarwinBoot.efi) and original open-source companion apps, plus LICENSE/NOTICE/THIRD_PARTY_NOTICES.md.
  - `--mode source-build`: distributes an audited 100% open-source source tarball
    (`opd2515-<release>-src.tar.gz`) + open-source UEFI loaders + open-source companion apps
    so tablets perform zero-PC local incremental compilation & XnuPrelink on-device into p17
    `macos-next` with Boot Guard protection.

Private local testing only (NEVER upload to public GitHub Releases):
  - `--mode local-offline-bootimg`: extracts payloads from a locally built boot.img into a
    local offline `.opdpkg` for host E2E tests or personal USB/AirDrop sideloading.

Private signing keys are NEVER committed to Git (default lookup: `OPD_OTA_SIGNING_KEY` or
gitignored `../capture/.ota_keys/ota-release.ed25519.key`).
"""
from __future__ import annotations

import argparse
import base64
import datetime as dt
import gzip
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import companion_freshness as comp_fresh
import prepare_esp_upgrade as peu  # reuse exact Android boot.img & FAT32 extractors
from prepare_runtime_inputs import (
    PINNED_ROOT_CONTENT_SHA256,
    compute_root_content_sha256_from_bundle,
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_ed25519_seed(key_path: Path) -> bytes:
    raw = key_path.read_bytes()
    txt = raw.decode("utf-8", errors="ignore").strip()
    if len(txt) == 64:
        try:
            return bytes.fromhex(txt)
        except ValueError:
            pass
    if len(raw) == 32:
        return raw
    raise ValueError(f"Unsupported Ed25519 private key format in {key_path} (expected 64-char hex or 32-byte raw seed)")


def ed25519_sign_and_pubkey(message: bytes, seed32: bytes) -> tuple[bytes, bytes]:
    """Return (sig64, pubkey32) using cryptography if available, else OpenSSL 3 PKCS#8."""
    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

        priv = Ed25519PrivateKey.from_private_bytes(seed32)
        sig = priv.sign(message)
        pub = priv.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
        priv.public_key().verify(sig, message)
        return sig, pub
    except ImportError:
        pass

    # Fallback: OpenSSL 3 pkeyutl with standard RFC 8410 Ed25519 PKCS#8 DER prefix
    pkcs8_der = bytes.fromhex("302e020100300506032b657004220420") + seed32
    with tempfile.TemporaryDirectory(prefix="opd-ed25519-") as td:
        td_p = Path(td)
        key_der = td_p / "key.der"
        msg_p = td_p / "msg.bin"
        sig_p = td_p / "sig.bin"
        pub_der = td_p / "pub.der"
        key_der.write_bytes(pkcs8_der)
        msg_p.write_bytes(message)
        subprocess.run(
            ["openssl", "pkeyutl", "-sign", "-inkey", str(key_der), "-keyform", "DER", "-rawin", "-in", str(msg_p), "-out", str(sig_p)],
            check=True,
        )
        subprocess.run(
            ["openssl", "pkey", "-in", str(key_der), "-inform", "DER", "-pubout", "-outform", "DER", "-out", str(pub_der)],
            check=True,
        )
        sig = sig_p.read_bytes()
        pub_bytes = pub_der.read_bytes()[-32:]
        assert len(sig) == 64 and len(pub_bytes) == 32
        return sig, pub_bytes


def parse_fw_spec(spec: str) -> dict[str, str]:
    # Format: /path/to/fw.mbn:sha256:Human Label  OR  /path/to/fw.mbn::Human Label
    parts = spec.split(":", 2)
    if len(parts) < 2:
        raise ValueError(f"Invalid --required-firmware spec (expected path:sha256:label): {spec}")
    path = parts[0]
    sha = parts[1]
    label = parts[2] if len(parts) > 2 else Path(path).name
    return {"path": path, "sha256": sha, "label": label}


# Canonical inputs produced by package_companions.sh and their installed entry points.
COMPANION_KITS = {
    "OPDTouchControl": ("OPDTouchControl.app.tar.zst", "org.unixnu.OPDTouchControl", "/Applications/OPDTouchControl.app"),
    "OPDPenBridge": ("OPDPenBridge-kit.tar.zst", "org.unixnu.opd-pen-bridge", "/Applications/OPDPenBridge.app"),
    "OPDCamera": ("OPDCamera-kit.tar.zst", "org.unixnu.opd-camera", "~/Library/OPDCamera/OPDCamera.systemextension"),
    "OPDUnlock": ("OPDUnlock-kit.tar.zst", "org.unixnu.OPDUnlockPlugin", "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle"),
    "opd-hw-check": ("opd-hw-check.tar.zst", "opd-hw-check", "~/bin/opd-hw-check"),
}


# Members of each kit and the code identifier of the signed ones, as OPDUpdaterEngine.kitFiles installs them.
KIT_MEMBERS: dict[str, dict[str, str]] = {
    "OPDTouchControl": {
        "OPDTouchControl.app": "org.unixnu.OPDTouchControl",
        "OPDTouchControl.app/Contents/Helpers/opd-updater": "opd-updater",
    },
    "OPDPenBridge": {"OPDPenBridge.app": "org.unixnu.opd-pen-bridge", "org.unixnu.opd-pen-bridge.plist": ""},
    "OPDCamera": {"OPDCamera.systemextension": "org.unixnu.opd-camera", "org.unixnu.opd-camera.user.plist": ""},
    "OPDUnlock": {
        "OPDUnlockPlugin.bundle": "org.unixnu.OPDUnlockPlugin",
        "opd-unlockd": "opd-unlockd",
        "opd-unlock-ctl": "opd-unlock-ctl",
        "opd-exit": "opd-exit",
        "org.unixnu.opd-unlockd.plist": "",
        "org.unixnu.opd-exit.plist": "",
        "restore_authdb.sh": "",
    },
    "opd-hw-check": {"opd-hw-check": "opd-hw-check"},
}
EXPECTED_TEAM_ID = "MH8YJ23A45"


CompanionSpec = tuple[str, str, str, Path]


def verify_companion_kit(cid: str, tar_bytes: bytes, team_id: str) -> None:
    """Refuse a kit that is incomplete or not signed by `team_id`: the updater on the tablet would reject it as well."""
    with tempfile.TemporaryDirectory(prefix="opd-kit-check-") as td:
        subprocess.run(["tar", "-xf", "-", "-C", td], input=tar_bytes, check=True)
        for member, identifier in KIT_MEMBERS[cid].items():
            path = Path(td) / member
            if not path.exists() or path.is_symlink():
                raise ValueError(f"Companion kit {cid} lacks {member}: run scripts/package_companions.sh")
            if not identifier:
                continue
            requirement = (f'=identifier "{identifier}" and anchor apple generic and '
                           f'certificate leaf[subject.OU] = "{team_id}"')
            result = subprocess.run(
                ["codesign", "--verify", "--deep", "--strict", "-R", requirement, str(path)],
                capture_output=True, text=True, check=False,
            )
            if result.returncode != 0:
                raise ValueError(f"Companion kit {cid}: {member} is not signed by team {team_id}. "
                                 f"Run scripts/package_companions.sh with that team's certificate. {result.stderr.strip()}")


def pack_companions(
    companions: list[CompanionSpec], out_dir: Path, release: str, team_id: str, *,
    repo_root: Path | None = None, commit: str | None = None,
) -> list[dict[str, object]]:
    """Write the companion assets. With `commit`, the standard kits come from that commit instead of the working tree."""
    kits = {cid for cid, _, _, src in companions if cid in COMPANION_KITS and src.name == COMPANION_KITS[cid][0]}
    if len(kits & {"OPDTouchControl", "OPDUnlock"}) == 1:
        raise ValueError("OPDTouchControl and OPDUnlock talk to each other and must be released together")
    entries: list[dict[str, object]] = []
    for cid, bundle_id, install_path, src_arc in companions:
        dst = out_dir / f"{cid}-{release}.tar.gz"
        if cid in kits:
            if commit:
                assert repo_root is not None
                packed = _read_commit_file(repo_root, commit, f"releases/companion/{src_arc.name}")
                if not packed:
                    raise ValueError(f"Missing committed companion: {src_arc.name}")
            else:
                packed = src_arc.read_bytes()
            # The stock macOS tar may depend on an external zstd outside launchd's PATH.
            raw = subprocess.check_output(["zstd", "-dc"], input=packed)
            verify_companion_kit(cid, raw, team_id)
            dst.write_bytes(gzip.compress(raw, mtime=0))
        elif src_arc.is_dir():
            with tarfile.open(dst, "w:gz") as tf:
                tf.add(src_arc, arcname=src_arc.name)
        elif src_arc.resolve() != dst.resolve():
            shutil.copy2(src_arc, dst)
        entries.append({
            "id": cid,
            "bundle_id": bundle_id,
            "install_path": install_path,
            "asset_name": dst.name,
            "size": dst.stat().st_size,
            "sha256": sha256_file(dst),
            "team_id": team_id,
        })
    return entries


def updater_version_for(companions: list[dict[str, object]], minimum: str, *, source_build: bool = False) -> str:
    """Updaters before 2.1.0 install the first bundle of a kit only."""
    if source_build or any(c["id"] in COMPANION_KITS and c["id"] != "OPDTouchControl" for c in companions):
        version = tuple(int(x) for x in minimum.lstrip("v").split(".") if x)
        if version < (2, 1, 0):
            return "2.1.0"
    return minimum


def release_companions(repo: Path, specs: list[CompanionSpec]) -> list[CompanionSpec]:
    result = list(specs)
    supplied = {item[0] for item in specs}
    if len(supplied) != len(specs):
        raise ValueError("Duplicate companion id")
    for cid, (name, bundle_id, target) in COMPANION_KITS.items():
        if cid not in supplied:
            result.append((cid, bundle_id, target, repo / "releases/companion" / name))
    return result


def parse_companion_spec(spec: str) -> tuple[str, str, str, Path]:
    # Format: id:bundle_id:install_path:archive_path
    if ":" not in spec:
        path = Path(spec)
        for cid, (name, bundle_id, target) in COMPANION_KITS.items():
            if path.name == name:
                return cid, bundle_id, target, path
    parts = spec.split(":", 3)
    if len(parts) != 4:
        raise ValueError(f"Invalid --companion spec (expected id:bundle_id:install_path:tar_gz_path): {spec}")
    return parts[0], parts[1], parts[2], Path(parts[3])


def read_tree_release(repo_root: Path) -> str:
    """The version of this tree from board/opd2515/RELEASE, empty when the file is missing."""
    try:
        return (repo_root / "board" / "opd2515" / "RELEASE").read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def default_key_path(repo_root: Path) -> Path:
    env = os.environ.get("OPD_OTA_SIGNING_KEY", "").strip()
    if env:
        return Path(env)
    return repo_root.parent / "capture" / ".ota_keys" / "ota-release.ed25519.key"


FORBIDDEN_SRC_PREFIXES = (
    "inputs/",
    "work/",
    "out/",
    "capture/",
    ".git/",
    "releases/opd2515-macos-27.3-boot.img",
)
FORBIDDEN_SRC_EXTS = {
    ".macho",
    ".mbn",
    ".fw",
    ".elf",
    ".img",
    ".dbr",
    ".opdpkg",
    ".ipsw",
    ".dmg",
    ".ko",
}


def _resolve_head(repo_root: Path) -> str:
    return subprocess.check_output(
        ["git", "-C", str(repo_root), "rev-parse", "--verify", "HEAD^{commit}"],
        text=True,
    ).strip()


def _read_commit_file(repo_root: Path, commit: str, rel: str) -> bytes | None:
    result = subprocess.run(
        ["git", "-C", str(repo_root), "show", f"{commit}:{rel}"],
        capture_output=True, check=False,
    )
    return result.stdout if result.returncode == 0 else None


def pack_compliant_source_tarball(
    repo_root: Path, out_tar: Path, *, commit: str | None = None,
) -> tuple[int, str]:
    """Pack the committed source tree, excluding proprietary/large release assets."""
    commit = commit or _resolve_head(repo_root)
    files = subprocess.check_output(
        ["git", "-C", str(repo_root), "ls-tree", "-r", "--name-only", "-z", commit],
    ).split(b"\x00")
    rel_paths = [f.decode("utf-8") for f in files if f]
    required_notices = {"LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md"}
    missing = required_notices - set(rel_paths)
    if missing:
        raise RuntimeError(f"Repository missing required compliance notice files: {sorted(missing)}")

    for rel in rel_paths:
        if rel.startswith(("releases/", "assets/screenshots/")):
            continue
        if any(rel.startswith(p) for p in FORBIDDEN_SRC_PREFIXES):
            raise RuntimeError(f"Forbidden path tracked in repository: {rel}")
        if Path(rel).suffix.lower() in FORBIDDEN_SRC_EXTS:
            raise RuntimeError(f"Forbidden binary extension tracked in repository: {rel}")

    # git archive reads the same immutable commit, including committed modes.
    # It does not pick up locally edited, staged, deleted or untracked files.
    with tempfile.TemporaryDirectory(prefix=".opd-source-", dir=out_tar.parent) as td:
        archive = Path(td).resolve() / out_tar.name
        subprocess.run(
            ["git", "-C", str(repo_root), "archive", "--format=tar.gz",
             f"--output={archive}", commit, "--", ".",
             ":(exclude)releases/", ":(exclude)assets/screenshots/"],
            check=True,
        )
        with tarfile.open(archive, "r:gz") as tf:
            missing = required_notices - {m.name for m in tf if m.isfile()}
        if missing:
            raise RuntimeError(f"Source archive missing required compliance notices: {sorted(missing)}")
        archive.replace(out_tar)
    return out_tar.stat().st_size, sha256_file(out_tar)


def extract_unixnu_commit_from_setup(repo_root: Path, *, commit: str | None = None) -> str:
    if commit is None:
        setup = repo_root / "scripts" / "setup_build.sh"
        content = setup.read_bytes() if setup.is_file() else None
    else:
        content = _read_commit_file(repo_root, commit, "scripts/setup_build.sh")
    if content is None:
        return ""
    for line in content.decode("utf-8").splitlines():
        if line.strip().startswith("UNIXNU_COMMIT="):
            return line.split("=", 1)[1].strip().strip('"').strip("'")
    return ""


def copy_compliance_notices(repo_root: Path, out_dir: Path, *, commit: str | None = None) -> None:
    for src_rel, dst_name in (
        ("LICENSE", "LICENSE"),
        ("NOTICE", "NOTICE"),
        ("THIRD_PARTY_NOTICES.md", "THIRD_PARTY_NOTICES.md"),
        ("releases/efi/LICENSE", "EFI-LICENSE.txt"),
    ):
        if commit is None:
            src = repo_root / src_rel
            if src.is_file():
                shutil.copy2(src, out_dir / dst_name)
        else:
            content = _read_commit_file(repo_root, commit, src_rel)
            if content is not None:
                (out_dir / dst_name).write_bytes(content)


def build_compliant_ota_release(
    *,
    mode: str,
    repo_root: Path,
    out_dir: Path,
    release: str,
    channel: str,
    git_sha: str,
    abi_epoch: int,
    breaking_level: str,
    min_updater_version: str,
    min_efi_version: str,
    required_vroot_sha256: str,
    required_root_content_sha256: str = "",
    required_firmware: list[dict[str, str]],
    changelog_md: str,
    unixnu_efi: Path | None,
    darwinboot_efi: Path | None,
    companions: list[tuple[str, str, str, Path]],
    signing_key_path: Path,
    kernel_args: str = "",
    team_id: str = EXPECTED_TEAM_ID,
    use_repacked_kits: bool = False,
) -> tuple[Path, Path, str]:
    assert mode in ("oss-only", "source-build")
    out_dir.mkdir(parents=True, exist_ok=True)
    seed = load_ed25519_seed(signing_key_path)
    source_commit = _resolve_head(repo_root) if mode == "source-build" else None
    copy_compliance_notices(repo_root, out_dir, commit=source_commit)

    comp_entries: list[dict[str, object]] = []
    if unixnu_efi is not None and unixnu_efi.is_file():
        asset_name = f"opd2515-{release}-UniXNU.efi"
        dst = out_dir / asset_name
        shutil.copy2(unixnu_efi, dst)
        comp_entries.append({
            "id": "UniXNU.efi",
            "esp_relpath": "UniXNU.efi",
            "stable_relpath": "UniXNU.efi",
            "asset_name": asset_name,
            "size": dst.stat().st_size,
            "sha256": sha256_file(dst),
            "required": False,
        })
    if darwinboot_efi is not None and darwinboot_efi.is_file():
        asset_name = f"opd2515-{release}-DarwinBoot.efi"
        dst = out_dir / asset_name
        shutil.copy2(darwinboot_efi, dst)
        comp_entries.append({
            "id": "DarwinBoot.efi",
            "esp_relpath": "Drivers/DarwinBoot.efi",
            "stable_relpath": "Drivers/DarwinBoot.efi",
            "asset_name": asset_name,
            "size": dst.stat().st_size,
            "sha256": sha256_file(dst),
            "required": False,
        })

    if source_commit:
        companions = release_companions(repo_root, companions)
    companion_entries = pack_companions(
        companions, out_dir, release, team_id, repo_root=repo_root,
        commit=None if use_repacked_kits else source_commit,
    )

    source_build_obj = None
    if mode == "source-build":
        src_asset = f"opd2515-{release}-src.tar.gz"
        src_tar = out_dir / src_asset
        src_size, src_sha = pack_compliant_source_tarball(repo_root, src_tar, commit=source_commit)
        source_build_obj = {
            "repo_url": "https://github.com/459217974/OPPO-Pad-Mini-macOS-Release.git",
            "ref": release,
            "commit": source_commit,
            "source_tarball_asset": src_asset,
            "source_tarball_sha256": src_sha,
            "source_tarball_size": src_size,
            "unixnu_fork_url": "https://github.com/GuangYiDing/UniXNU.git",
            "unixnu_commit": extract_unixnu_commit_from_setup(repo_root, commit=source_commit),
            "kernel_args": kernel_args,
            "requires_local_firmware_pins": [
                "board/opd2515/configs/gpu-firmware.pins",
                "board/opd2515/configs/wifi-bdf.pins",
            ],
        }

    min_updater_version = updater_version_for(companion_entries, min_updater_version, source_build=mode == "source-build")
    manifest: dict[str, object] = {
        "schema_version": 2,
        "ota_mode": "source_build" if mode == "source-build" else "oss_only",
        "release": release,
        "channel": channel,
        "published_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git_sha": git_sha,
        "abi_epoch": abi_epoch,
        "breaking_level": breaking_level,
        "min_updater_version": min_updater_version,
        "min_efi_version": min_efi_version,
        "required_root_vroot_sha256": required_vroot_sha256,
        "required_root_content_sha256": required_root_content_sha256,
        "required_firmware": required_firmware,
        "kernel_args": kernel_args,
        "changelog_md": changelog_md,
        "components": comp_entries,
        "companions": companion_entries,
    }
    if source_build_obj is not None:
        manifest["source_build"] = source_build_obj

    manifest_bytes = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_bytes(manifest_bytes)

    sig64, pub32 = ed25519_sign_and_pubkey(manifest_bytes, seed)
    sig_path = out_dir / "manifest.json.sig"
    sig_path.write_text(base64.b64encode(sig64).decode("ascii") + "\n", encoding="utf-8")
    return manifest_path, sig_path, pub32.hex()


def build_ota_release(
    *,
    boot_img: Path,
    out_dir: Path,
    release: str,
    channel: str,
    git_sha: str,
    abi_epoch: int,
    breaking_level: str,
    min_updater_version: str,
    min_efi_version: str,
    required_vroot_sha256: str,
    required_root_content_sha256: str | None = None,
    required_firmware: list[dict[str, str]],
    changelog_md: str,
    darwinboot_efi: Path | None,
    companions: list[tuple[str, str, str, Path]],
    signing_key_path: Path,
    pack_opdpkg: bool,
    team_id: str = EXPECTED_TEAM_ID,
) -> tuple[Path, Path, str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    seed = load_ed25519_seed(signing_key_path)

    with tempfile.TemporaryDirectory(prefix="opd-ota-build-") as td:
        td_p = Path(td)
        img_to_read = boot_img
        if boot_img.name.lower().endswith(".zst"):
            img_to_read = td_p / "boot.img"
            subprocess.run(["zstd", "-d", "-f", str(boot_img), "-o", str(img_to_read)], check=True)

        ramdisk_path = td_p / "payload-ramdisk.fat32.img"
        ramdisk_path.write_bytes(peu.extract_ramdisk_bytes(img_to_read))
        raw_dir = td_p / "raw"
        raw_dir.mkdir()
        optional_extract = {"EFI/UniXNU/Drivers/DarwinBoot.efi": "DarwinBoot.efi"} if darwinboot_efi is None else None
        embedded_toml = peu.extract_from_fat32(ramdisk_path, raw_dir, optional_files=optional_extract)
        kernel_args = peu.parse_xnu_args(embedded_toml)

        # Also pick up DarwinBoot.efi extracted from ramdisk if not explicitly passed
        db_src = darwinboot_efi
        if db_src is None:
            cand = raw_dir / "DarwinBoot.efi"
            if cand.is_file():
                db_src = cand

        comp_entries = []
        created_assets: list[Path] = []
        for name in peu.PAYLOAD_FILES:
            suffix = name[len("kernel.macho"):]
            asset_name = f"opd2515-{release}-{name}"
            dst = out_dir / asset_name
            shutil.copy2(raw_dir / name, dst)
            created_assets.append(dst)
            comp_entries.append({
                "id": name,
                "esp_relpath": f"Payloads/kernel-next.macho{suffix}",
                "stable_relpath": f"Payloads/kernel-stable.macho{suffix}",
                "asset_name": asset_name,
                "size": dst.stat().st_size,
                "sha256": sha256_file(dst),
                "required": True,
            })

        if db_src is not None and db_src.is_file():
            asset_name = f"opd2515-{release}-DarwinBoot.efi"
            dst = out_dir / asset_name
            shutil.copy2(db_src, dst)
            created_assets.append(dst)
            comp_entries.append({
                "id": "DarwinBoot.efi",
                "esp_relpath": "Drivers/DarwinBoot.efi",
                "stable_relpath": "Drivers/DarwinBoot.efi",
                "asset_name": asset_name,
                "size": dst.stat().st_size,
                "sha256": sha256_file(dst),
                "required": False,
            })

        companion_entries = pack_companions(companions, out_dir, release, team_id)
        created_assets.extend(out_dir / str(entry["asset_name"]) for entry in companion_entries)
        min_updater_version = updater_version_for(companion_entries, min_updater_version)

        effective_root_content_sha256 = required_root_content_sha256
        if effective_root_content_sha256 is None:
            vroot_file = raw_dir / "kernel.macho.vroot"
            if vroot_file.is_file():
                vroot_bytes = vroot_file.read_bytes()
                if vroot_bytes[:8] == b"VROOTB01":
                    effective_root_content_sha256 = compute_root_content_sha256_from_bundle(vroot_bytes)
            if effective_root_content_sha256 is None:
                effective_root_content_sha256 = ""

        manifest = {
            "schema_version": 1,
            "release": release,
            "channel": channel,
            "published_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "git_sha": git_sha,
            "abi_epoch": abi_epoch,
            "breaking_level": breaking_level,
            "min_updater_version": min_updater_version,
            "min_efi_version": min_efi_version,
            "required_root_vroot_sha256": required_vroot_sha256,
            "required_root_content_sha256": effective_root_content_sha256,
            "required_firmware": required_firmware,
            "kernel_args": kernel_args,
            "changelog_md": changelog_md,
            "components": comp_entries,
            "companions": companion_entries,
        }

        manifest_bytes = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        manifest_path = out_dir / "manifest.json"
        manifest_path.write_bytes(manifest_bytes)

        sig64, pub32 = ed25519_sign_and_pubkey(manifest_bytes, seed)
        sig_path = out_dir / "manifest.json.sig"
        sig_path.write_text(base64.b64encode(sig64).decode("ascii") + "\n", encoding="utf-8")

        if pack_opdpkg:
            pkg_path = out_dir / f"opd2515-{release}.opdpkg"
            with tarfile.open(pkg_path, "w:gz") as tf:
                tf.add(manifest_path, arcname="manifest.json")
                tf.add(sig_path, arcname="manifest.json.sig")
                for a in created_assets:
                    tf.add(a, arcname=a.name)

        return manifest_path, sig_path, pub32.hex()


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description="Build & Ed25519-sign OPD2515 compliant OTA manifest and assets.")
    ap.add_argument(
        "--mode",
        choices=("oss-only", "source-build", "local-offline-bootimg"),
        default=None,
        help="oss-only (open-source EFI + companions), source-build (zero-PC on-device kernel build OTA), "
             "or local-offline-bootimg (private local offline .opdpkg testing only; never publish).",
    )
    ap.add_argument("--boot-img", type=Path, default=None, help="Input local boot.img (required ONLY for --mode local-offline-bootimg)")
    ap.add_argument("--release", default=None,
                    help="Release version tag (default: board/opd2515/RELEASE, the version kernels built from this tree report)")
    ap.add_argument("--channel", choices=("stable", "prerelease"), default="stable")
    ap.add_argument("--git-sha", default="", help="Short git SHA (defaults to HEAD)")
    ap.add_argument("--abi-epoch", type=int, default=1)
    ap.add_argument("--breaking-level", choices=("none", "companion", "efi", "root_vroot"), default="none")
    ap.add_argument("--min-updater-version", default="1.0.0")
    ap.add_argument("--min-efi-version", default="0x3d,0x3e-74ed59f")
    ap.add_argument("--required-vroot-sha256", default="")
    ap.add_argument(
        "--required-root-content-sha256",
        default=None,
        help="Canonical VROOTC01 root content SHA-256 (default: auto-computed from PINNED_ROOT_WINDOWS "
             "in source-build mode, or from boot.img VROOTB01 in local-offline-bootimg mode; pass '' to omit).",
    )
    ap.add_argument("--required-firmware", action="append", default=[], help="Spec: path:sha256:label")
    ap.add_argument("--changelog", type=Path, default=None, help="Markdown changelog file")
    ap.add_argument("--unixnu-efi", type=Path, default=None, help="Optional open-source UniXNU.efi binary")
    ap.add_argument("--darwinboot-efi", type=Path, default=None, help="Optional open-source DarwinBoot.efi binary")
    ap.add_argument("--kernel-args", default="", help="Optional kernel boot args for source-build mode")
    ap.add_argument("--companion", action="append", default=[], help="Standard kit path or id:bundle_id:install_path:tar_gz_or_app_dir")
    ap.add_argument(
        "--auto-repack-companions",
        action="store_true",
        help="Automatically run scripts/package_companions.sh before building public OTA assets if any companion kit is stale",
    )
    ap.add_argument(
        "--allow-stale-companions",
        action="store_true",
        help="Skip freshness gate when bundling companion archives from releases/companion/",
    )
    ap.add_argument("--key", type=Path, default=None, help="Offline Ed25519 private key path (never committed)")
    ap.add_argument("--out", type=Path, required=True, help="Output directory for OTA assets")
    ap.add_argument("--pack-opdpkg", action="store_true", help="Emit private local offline opd2515-<release>.opdpkg archive (local-offline-bootimg only)")
    args = ap.parse_args()

    tree_release = read_tree_release(repo_root)
    if args.release is None:
        if not tree_release:
            print("ERROR: no --release and no board/opd2515/RELEASE", file=sys.stderr)
            return 2
        args.release = tree_release
    elif tree_release and args.release != tree_release:
        print(f"WARNING: --release {args.release} differs from board/opd2515/RELEASE ({tree_release}); "
              "kernels built from this tree report the latter", file=sys.stderr)

    mode = args.mode
    if mode is None:
        mode = "local-offline-bootimg" if args.boot_img is not None else "oss-only"

    git_sha = args.git_sha
    if not git_sha:
        try:
            git_sha = subprocess.check_output(["git", "-C", str(repo_root), "rev-parse", "--short=8", "HEAD"], text=True).strip()
        except Exception:
            git_sha = "unknown"

    changelog_md = args.changelog.read_text(encoding="utf-8") if args.changelog else f"## {args.release}\n- OPD2515 OTA release"
    fw_reqs = [parse_fw_spec(s) for s in args.required_firmware]
    comp_specs = [parse_companion_spec(s) for s in args.companion]
    key_path = args.key or default_key_path(repo_root)

    if mode in ("oss-only", "source-build"):
        if args.boot_img is not None:
            ap.error(f"--boot-img is forbidden in compliant public mode --mode {mode} (never distribute prebuilt kernel/boot images)")
        if args.pack_opdpkg:
            ap.error(f"--pack-opdpkg is not used in --mode {mode}")
        releases_comp_dir = (repo_root / "releases" / "companion").resolve()
        referenced_kits: set[str] = set()
        archive_to_kit = {
            (repo_root / "releases" / archive_rel).resolve(): kit
            for kit, archive_rel, _ in comp_fresh.KIT_SPECS
        }
        effective_specs = release_companions(repo_root, comp_specs) if mode == "source-build" else comp_specs
        for _, _, _, src_arc in effective_specs:
            resolved_arc = src_arc.resolve()
            if resolved_arc in archive_to_kit:
                referenced_kits.add(archive_to_kit[resolved_arc])
            elif releases_comp_dir in resolved_arc.parents:
                referenced_kits.update(kit for kit, _, _ in comp_fresh.KIT_SPECS)
        if args.auto_repack_companions:
            rc_sync = comp_fresh.sync_companions(
                repo_root,
                all_if_stale=True,
                refresh_trust=False,
                only_kits=None,
            )
            if rc_sync != 0:
                return rc_sync
        elif referenced_kits and not args.allow_stale_companions:
            statuses = comp_fresh.check_companions(repo_root, only_kits=referenced_kits)
            stale = [s for s in statuses if s.stale]
            if stale:
                details = "; ".join(f"{s.kit} ({s.reason})" for s in stale)
                print(
                    f"ERROR: Refusing to build public OTA release with stale companion kit(s): {details}\n"
                    f"       Re-run with --auto-repack-companions, run 'bash scripts/package_companions.sh', "
                    f"or pass --allow-stale-companions to override.",
                    file=sys.stderr,
                )
                return 2
        req_content = args.required_root_content_sha256
        if req_content is None:
            req_content = PINNED_ROOT_CONTENT_SHA256 if mode == "source-build" else ""
        m_path, s_path, pub_hex = build_compliant_ota_release(
            mode=mode,
            repo_root=repo_root,
            out_dir=args.out,
            release=args.release,
            channel=args.channel,
            git_sha=git_sha,
            abi_epoch=args.abi_epoch,
            breaking_level=args.breaking_level,
            min_updater_version=args.min_updater_version,
            min_efi_version=args.min_efi_version,
            required_vroot_sha256=args.required_vroot_sha256,
            required_root_content_sha256=req_content,
            required_firmware=fw_reqs,
            changelog_md=changelog_md,
            unixnu_efi=args.unixnu_efi,
            darwinboot_efi=args.darwinboot_efi,
            companions=comp_specs,
            signing_key_path=key_path,
            kernel_args=args.kernel_args,
            use_repacked_kits=args.auto_repack_companions,
        )
    else:
        if args.boot_img is None:
            ap.error("--mode local-offline-bootimg requires --boot-img")
        m_path, s_path, pub_hex = build_ota_release(
            boot_img=args.boot_img,
            out_dir=args.out,
            release=args.release,
            channel=args.channel,
            git_sha=git_sha,
            abi_epoch=args.abi_epoch,
            breaking_level=args.breaking_level,
            min_updater_version=args.min_updater_version,
            min_efi_version=args.min_efi_version,
            required_vroot_sha256=args.required_vroot_sha256,
            required_root_content_sha256=args.required_root_content_sha256,
            required_firmware=fw_reqs,
            changelog_md=changelog_md,
            darwinboot_efi=args.darwinboot_efi,
            companions=comp_specs,
            signing_key_path=key_path,
            pack_opdpkg=args.pack_opdpkg,
        )
    print(f"OK: Signed OTA manifest ({mode}) -> {m_path}")
    print(f"    Signature          -> {s_path}")
    print(f"    Ed25519 Public Key -> {pub_hex}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
