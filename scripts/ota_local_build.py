#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""On-device / host self-hosted compliant OTA local builder for OPPO Pad Mini (OPD2515).

Allows zero-PC on-device dual-slot kernel OTA without ever distributing Apple closed-source
kexts/trustcache/corecrypto, Qualcomm/OPPO proprietary firmware, or GPL-2.0-only linked
kernel binaries:
  - `check`: verifies local builder readiness (toolchain, UniXNU checkout, user-extracted
    firmware matching *.pins, and the kernelcache for the selected macOS build).
  - `fetch-kernelcache`: downloads ONLY the ~30 MiB unencrypted LZFSE IM4P KernelCache
    directly from Apple's official CDN via HTTP Range requests, decompresses via macOS
    native `/usr/bin/compression_tool`, extracts the arm64 slice, and checks its SHA-256 pin.
  - `init`: one-command initialization of `/Library/Application Support/OPDUpdater/builder`.
  - `build`: safely extracts an Ed25519-verified `opd2515-<release>-src.tar.gz`, performs an
    incremental local build, extracts the 5 ESP payload files + kernel_args into `--out-dir`,
    and emits NDJSON progress events for `opd-updater` / `OPDTouchControl`.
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
import tarfile
import tempfile
import urllib.request
from pathlib import Path
from typing import Any

HELPER_MODULES = ("firmware_pins.py", "adrenometal_patches.py")


def _add_firmware_pins_search_path(script_dir: Path, app_ota_dir: Path) -> None:
    sys.path.insert(0, str(script_dir))
    # An older daemon copies ota_local_build.py without the helpers it did not know.
    # During that transition, load the copies already included in the upgraded app.
    if any(not (script_dir / name).is_file() and (app_ota_dir / name).is_file() for name in HELPER_MODULES):
        sys.path.insert(1, str(app_ota_dir))


_add_firmware_pins_search_path(
    Path(__file__).resolve().parent,
    Path("/Applications/OPDTouchControl.app/Contents/Resources/ota"),
)
from firmware_pins import fingerprint_file, matches_pin, read_pins
import adrenometal_patches

DEFAULT_WORKSPACE = Path("/Library/Application Support/OPDUpdater/builder")
OS_BUILD = os.environ.get("OPD_OS_BUILD") or "26C5035r"
OS_PROFILES = {"26C5035r": "macos-27.3-26C5035r", "26C91": "macos-27.3.1-26C91"}
if OS_BUILD not in OS_PROFILES:
    raise SystemExit(f"OPD_OS_BUILD={OS_BUILD}: supported builds are 26C5035r and 26C91")
OS_PROFILE = OS_PROFILES[OS_BUILD]
DEFAULT_IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallSeed/"
    "53df7654-4865-4259-8dae-30177b76f104/"
    "UniversalMac_27.3_26C5035r_Restore.ipsw"
)
DEFAULT_KERNELCACHE_PIN = "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9"
APPLE_CACHE_REL = Path("apple-cache")
if OS_BUILD == "26C91":
    DEFAULT_IPSW_URL = os.environ.get("UNIXNU_IPSW") or "UniversalMac_27.3.1_26C91_Restore.ipsw"
    DEFAULT_KERNELCACHE_PIN = "0c825660283362c6cfaf03a042f4d3e819d1c83d75b9d8fef980db0965157b87"
    APPLE_CACHE_REL /= OS_BUILD
PAYLOAD_FILES = (
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.vroot",
    "kernel.macho.trustcache",
    "kernel.macho.gpuaddon",
)
FORBIDDEN_TAR_PREFIXES = (
    "inputs/",
    "work/",
    "out/",
    "capture/",
    ".git/",
)


def emit_progress(enabled: bool, stage: str, message: str, fraction: float) -> None:
    if not enabled:
        return
    ev = {
        "type": "progress",
        "stage": stage,
        "message": message,
        "fraction": max(0.0, min(1.0, float(fraction))),
        "bytesDone": 0,
        "bytesTotal": 0,
    }
    sys.stdout.write(json.dumps(ev, ensure_ascii=False, sort_keys=True) + "\n")
    sys.stdout.flush()


# The same bound as OPDSleepGuard.timeoutSeconds in opd-updater: a step that hangs keeps the system awake this long at most.
KEEP_AWAKE_MAX_SEC = 2 * 60 * 60


def keep_awake() -> None:
    """Hold off idle system sleep until this process exits, as softwareupdated does for a macOS update: a sleep would stop
    the work halfway. `caffeinate -i -w` holds a PreventUserIdleSystemSleep assertion until the given process ends, and
    `-t` for KEEP_AWAKE_MAX_SEC at most; the display still goes off as set in System Settings."""
    caffeinate = Path("/usr/bin/caffeinate")
    if not caffeinate.exists():
        return
    try:
        subprocess.Popen([str(caffeinate), "-i", "-t", str(KEEP_AWAKE_MAX_SEC), "-w", str(os.getpid())],
                         stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    except OSError as error:
        print(f"WARNING: caffeinate: {error}; the system may sleep during this step", file=sys.stderr)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_workspace_firmware(workspace: Path, pins_dir: Path | None) -> tuple[bool, list[str]]:
    missing: list[str] = []
    specs = [
        ("gpu-firmware.pins", workspace / "inputs" / "gpu-firmware", ("gen80900_gmu.bin", "gen80900_sqe.fw", "gen80900_zap.mbn")),
        ("wifi-bdf.pins", workspace / "inputs" / "wifi-bdf", ("bdwlan.elf", "regdb.bin")),
    ]
    for pins_name, fw_dir, fallback_names in specs:
        try:
            pins = read_pins(pins_dir / pins_name) if pins_dir else {}
        except (OSError, ValueError):
            missing.append(f"firmware:{pins_name} (missing or invalid pin manifest)")
            continue
        expected_names = sorted(pins) if pins else list(fallback_names)
        for fname in expected_names:
            fp = fw_dir / fname
            if not fp.is_file():
                missing.append(f"firmware:{fw_dir.name}/{fname} (missing)")
                continue
            if fname in pins:
                digest, size = fingerprint_file(fp)
                if not matches_pin(pins[fname], digest, size):
                    missing.append(f"firmware:{fw_dir.name}/{fname} (sha256/size mismatch)")
    return (len(missing) == 0), missing


OS_OUT_REL = Path("out/opd2515") / OS_PROFILE / "opd2515_macos"
RUNTIME_REL = OS_OUT_REL / "runtime"
ROOT_POLICY_REL = OS_OUT_REL / "tree/build" / f"verified-root-{OS_BUILD}"
PAYLOAD_IMG_REL = OS_OUT_REL / "payload/payload.img"
IPSW_KC_REL = Path("out/ipsw") / OS_BUILD / "kernelcache.decompressed"
REQUIRED_LLVM_TOOLS = ("clang", "lld-link", "llvm-lib", "llvm-rc", "llvm-objdump")


def discover_llvm_bin(workspace: Path) -> Path | None:
    """Locate an LLVM/LLD toolchain directory suitable for UniXNU CLANGPDB + kernel builds."""
    cands: list[Path] = []
    env_bin = os.environ.get("OPD_LLVM_BIN", "").strip() or os.environ.get("CLANG_BIN", "").strip()
    if env_bin:
        cands.append(Path(env_bin))
    for base in (workspace / "work" / "toolchain", workspace / "toolchain"):
        if base.is_dir():
            for d in sorted(base.glob("LLVM-*/bin"), reverse=True):
                cands.append(d)
            if (base / "bin").is_dir():
                cands.append(base / "bin")
    cands.extend([
        Path("/opt/homebrew/opt/llvm/bin"),
        Path("/usr/local/opt/llvm/bin"),
    ])
    for d in cands:
        if d.is_dir() and all((d / t).is_file() and os.access(d / t, os.X_OK) for t in REQUIRED_LLVM_TOOLS):
            return d.resolve()
    return None


def discover_dtc(workspace: Path) -> Path | None:
    """Locate Device Tree Compiler (`dtc`)."""
    env_dtc = os.environ.get("OPD_DTC_BIN", "").strip()
    cands: list[Path] = []
    if env_dtc:
        cands.append(Path(env_dtc))
    cands.extend([
        workspace / "work" / "toolchain" / "bin" / "dtc",
        workspace / "toolchain" / "bin" / "dtc",
        Path("/opt/homebrew/bin/dtc"),
        Path("/usr/local/bin/dtc"),
    ])
    which_dtc = shutil.which("dtc")
    if which_dtc:
        cands.append(Path(which_dtc))
    for p in cands:
        if p.is_file() and os.access(p, os.X_OK):
            return p.resolve()
    return None


def _import_builder_input(src: Path, dst: Path) -> None:
    """Publish only a completed copy. Subsequent init runs reuse any existing file."""
    with tempfile.TemporaryDirectory(prefix=".opd-import-", dir=dst.parent) as td:
        staged = Path(td) / dst.name
        shutil.copy2(src, staged)
        # Link within the destination filesystem so publication is atomic and
        # cannot replace a file another init created while we were copying.
        os.link(staged, dst)


def _sized_data_seed(directory: Path) -> Path | None:
    """Use the final seed produced by prepare_runtime_inputs, never guess between sizes."""
    names = ("data-306g.dbr", "data-128g.dbr", "data-96g.dbr")
    seeds = [directory / name for name in names if (directory / name).is_file()]
    if len(seeds) > 1:
        raise ValueError(f"Multiple Data seeds in {directory}. Provide only the intended size.")
    return seeds[0] if seeds else None


def find_runtime_payloads(workspace: Path) -> dict[str, Path | None]:
    rt = workspace / "work" / "UniXNU" / RUNTIME_REL
    gpu = rt / "opd2515-gpu-addon.bin"
    tc = rt / "opd2515-owner-trust-gpu.bundle"
    data = _sized_data_seed(rt) or next(
        (rt / n for n in ("data-ram2g.dbr", "scratch-data.img") if (rt / n).is_file()), None
    )
    return {
        "gpu_addon": gpu if gpu.is_file() else None,
        "owner_trust_cache": tc if tc.is_file() else None,
        "data_ramdisk": data,
    }


def ensure_kernelcache_link(workspace: Path) -> Path | None:
    src = workspace / APPLE_CACHE_REL / "kernelcache.decompressed"
    dst = workspace / "work" / "UniXNU" / IPSW_KC_REL
    candidate = dst if dst.is_file() else src
    if candidate.is_file() and sha256_file(candidate) != DEFAULT_KERNELCACHE_PIN:
        raise RuntimeError(f"KernelCache does not match macOS {OS_BUILD}: {candidate}")
    if dst.is_file():
        return dst
    if src.is_file():
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.is_symlink() or dst.exists():
            dst.unlink()
        os.symlink(src.resolve(), dst)
        return dst
    return None


def ensure_workspace_root_policies(
    unixnu_dir: Path,
    scripts_dirs: list[Path | None],
) -> dict[str, Any] | None:
    """Reuse the verified-root owner key for the selected build, or generate once if absent.

    Preserves the device's per-installation RSA-3072 owner key across local OTA rebuilds so
    the device's own VerifiedRoot trust anchor stays stable while keeping VROOTC01 content identical.
    """
    mod = _load_runtime_helper(scripts_dirs)
    return mod.ensure_root_policies(unixnu_dir, force=False) if mod else None


def _load_runtime_helper(scripts_dirs: list[Path | None]) -> Any | None:
    """scripts/prepare_runtime_inputs.py from the first of scripts_dirs that has it."""
    helper_path: Path | None = None
    for d in scripts_dirs:
        if d is not None:
            cand = d / "prepare_runtime_inputs.py"
            if cand.is_file():
                helper_path = cand
                break
    if helper_path is None:
        return None
    spec = importlib.util.spec_from_file_location("_opd_prepare_runtime_inputs", helper_path)
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def installed_cameras(users_root: Path = Path("/Users")) -> list[Path]:
    """The OPDCamera extensions installed on this tablet (OPDCamera-kit install.sh puts one in each user's Library)."""
    return sorted(p for p in users_root.glob("*/Library/OPDCamera/OPDCamera.systemextension") if p.is_dir())


def record_installed_cameras(runtime: Path, helper: Any, cameras: list[Path], imported: list[Path] = ()) -> list[str]:
    """Add the CDHashes of the installed OPDCameras, and those of the camera records in `imported`, to the camera record
    next to the imported trust bundle, so that the builds made from it keep trusting them (AMFI refuses to start an
    OPDCamera the trust cache does not hold). Returns the warnings for the build log."""
    record = runtime / helper.CAMERA_TRUST_RECORD
    try:
        known = set(helper.read_camera_record(record))
    except ValueError as error:
        return [f"{error}; {record.name} not updated"]
    warnings: list[str] = []
    merged = set(known)
    for source in imported:
        try:
            merged |= set(helper.read_camera_record(source))
        except ValueError as error:
            warnings.append(f"{error}; its cameras are not merged into {record}")
    hashes: set[str] = set()
    for camera in cameras:
        binary = helper.opd_camera_executable(camera)
        try:
            if binary is None:
                raise RuntimeError("no OPDCamera executable in the bundle")
            hashes.add(helper._codesign_cdhash(binary))
        except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
            warnings.append(f"cannot read the CDHash of {camera}: {error}")
    if not hashes:
        found = ", ".join(map(str, cameras)) or "none in any user's Library/OPDCamera"
        warnings.append(f"no installed OPDCamera found ({found}); later builds trust only the cameras in {record.name} "
                        "and the OPDCamera of the camera kit they get")
    else:
        try:
            trusted = helper.trust_bundle_cdhashes(runtime / "opd2515-owner-trust-gpu.bundle")
        except (OSError, ValueError, struct.error) as error:
            warnings.append(f"cannot read the imported trust bundle: {error}")
            trusted = hashes
        for value in sorted(hashes - trusted):
            warnings.append(f"the installed OPDCamera {value} is not in the imported trust bundle; the next build trusts it")
    merged |= hashes
    if merged != known:
        helper.write_camera_record(record, merged)
    return warnings


def write_unixnu_local_toml(workspace: Path, device_dir: Path, llvm_bin: Path) -> Path:
    unixnu_dir = workspace / "work" / "UniXNU"
    rt = find_runtime_payloads(workspace)
    data_name = rt["data_ramdisk"].name if rt["data_ramdisk"] else "data-306g.dbr"
    toml_path = unixnu_dir / "unixnu.local.toml"
    content = (
        "# Auto-generated by ota_local_build.py for compliant on-device OTA builds.\n"
        "[build]\n"
        f'device = "{device_dir.resolve()}"\n'
        f'clang_bin = "{llvm_bin.resolve()}"\n'
        'unique_chip_id = "0000060525150001"\n'
        f'owner_trust_cache = "{RUNTIME_REL}/opd2515-owner-trust-gpu.bundle"\n'
        f'gpu_addon = "{RUNTIME_REL}/opd2515-gpu-addon.bin"\n'
        f'data_ramdisk = "{RUNTIME_REL}/{data_name}"\n'
    )
    toml_path.write_text(content, encoding="utf-8")
    return toml_path


def check_builder(workspace: Path, pins_dir: Path | None) -> dict[str, Any]:
    mock_cmd = os.environ.get("OPD_OTA_BUILDER_MOCK_CMD", "").strip()
    if mock_cmd:
        ready = workspace.is_dir() and (workspace / ".mock-builder-ready").is_file()
        missing = [] if ready else ["mock_builder_marker (.mock-builder-ready)"]
        return {
            "ready": ready,
            "workspace": str(workspace),
            "mock": True,
            "missing": missing,
            "detail": "Mock builder ready" if ready else f"Mock builder not initialized at {workspace}",
            "remediation": f"Initialize local builder workspace at {workspace}",
        }

    missing: list[str] = []
    for tool_name in ("git", "python3"):
        if not shutil.which(tool_name):
            missing.append(f"toolchain:{tool_name}")

    llvm_bin = discover_llvm_bin(workspace)
    if llvm_bin is None:
        missing.append("toolchain:llvm-23(clang/lld-link/llvm-objdump)")

    dtc_bin = discover_dtc(workspace)
    if dtc_bin is None:
        missing.append("toolchain:dtc")

    unixnu_cli = workspace / "work" / "UniXNU" / "unixnu"
    if not unixnu_cli.is_file():
        missing.append("unixnu:work/UniXNU/unixnu")

    kc_candidates = [
        workspace / APPLE_CACHE_REL / "kernelcache.decompressed",
        workspace / "work" / "UniXNU" / IPSW_KC_REL,
    ]
    active_kc = next((p for p in reversed(kc_candidates) if p.is_file()), None)
    if active_kc is None:
        missing.append("apple_cache:kernelcache.decompressed")
    elif sha256_file(active_kc) != DEFAULT_KERNELCACHE_PIN:
        missing.append(f"apple_cache:kernelcache.decompressed (expected {OS_BUILD})")

    _, fw_missing = verify_workspace_firmware(workspace, pins_dir)
    missing.extend(fw_missing)

    try:
        rt = find_runtime_payloads(workspace)
    except ValueError as exc:
        missing.append(f"runtime:data_ramdisk ({exc})")
    else:
        for rk in ("gpu_addon", "owner_trust_cache", "data_ramdisk"):
            if rt[rk] is None:
                missing.append(f"runtime:{rk}")

    ready = len(missing) == 0
    if ready:
        detail = f"本机合规构建环境就绪（{workspace} · LLVM={llvm_bin} · dtc={dtc_bin}）"
        remediation = ""
    else:
        detail = "缺少本地增量构建所需依赖：" + ", ".join(missing[:6])
        remediation = (
            f"在平板终端执行 `sudo opd-updater init-builder --workspace {shlex.quote(str(workspace))}` "
            "以初始化本机 UniXNU 工作区、LLVM/dtc 工具链、Apple KernelCache、本机固件与 p17 运行时载荷（仅需执行一次）。"
        )
        if any(item.startswith("runtime:") for item in missing):
            remediation += (
                "请在上述命令后加 `--runtime-dir <目录>`（本机 GPU 插件、信任缓存和一份匹配容量的 Data 种子）"
                "或 `--esp-dir <目录>`（本机已有的 ESP 目录备份或只读挂载根目录）。"
                "`--fw-dir` 只导入固件。"
            )
    return {
        "ready": ready,
        "workspace": str(workspace),
        "mock": False,
        "llvm_bin": str(llvm_bin) if llvm_bin else "",
        "dtc_bin": str(dtc_bin) if dtc_bin else "",
        "missing": missing,
        "detail": detail,
        "remediation": remediation,
    }


def _http_range(
    url: str, start: int, end_inclusive: int, timeout: int = 60,
    *, total_length: int | None = None,
) -> bytes:
    if start < 0 or end_inclusive < start or (
        total_length is not None and end_inclusive >= total_length
    ):
        raise RuntimeError(f"Invalid IPSW byte range {start}-{end_inclusive} (size={total_length})")
    expected = end_inclusive - start + 1
    req = urllib.request.Request(
        url,
        headers={
            "Range": f"bytes={start}-{end_inclusive}",
            "Accept-Encoding": "identity",
            "User-Agent": "OPD2515-Updater/2.0",
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        # A server may ignore Range and return the entire multi-GB IPSW (HTTP 200).
        # Check the single-part 206 metadata before consuming any response bytes.
        if resp.status != 206:
            raise RuntimeError(f"Expected HTTP 206 for IPSW byte range, got {resp.status}")
        content_range = resp.headers.get("Content-Range", "").strip()
        match = re.fullmatch(r"bytes ([0-9]+)-([0-9]+)/([0-9]+|\*)", content_range, re.IGNORECASE)
        if match is None or (int(match[1]), int(match[2])) != (start, end_inclusive):
            raise RuntimeError(f"Unexpected IPSW Content-Range: {content_range!r}")
        if match[3] != "*":
            reported_total = int(match[3])
            if reported_total <= end_inclusive or (
                total_length is not None and reported_total != total_length
            ):
                raise RuntimeError(f"Unexpected IPSW Content-Range size: {content_range!r}")
        encoding = resp.headers.get("Content-Encoding", "identity").strip().lower()
        if encoding != "identity":
            raise RuntimeError(f"Unexpected IPSW Content-Encoding: {encoding!r}")
        content_length = resp.headers.get("Content-Length")
        if content_length is not None and (
            not content_length.strip().isdecimal() or int(content_length) != expected
        ):
            raise RuntimeError(f"Unexpected IPSW Content-Length for byte range: {content_length!r}")

        # Also bound reads when Content-Length is absent (e.g. chunked transfer).
        data = resp.read(expected + 1)
        if len(data) != expected:
            raise RuntimeError(f"IPSW range body length mismatch: got {len(data)}, expected {expected}")
        return data


def _http_content_length(url: str, timeout: int = 30) -> int:
    req = urllib.request.Request(
        url, method="HEAD",
        headers={"Accept-Encoding": "identity", "User-Agent": "OPD2515-Updater/2.0"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        cl = resp.headers.get("Content-Length", "").strip()
        if resp.status != 200 or not cl.isdecimal() or int(cl) <= 0:
            raise RuntimeError(f"Invalid IPSW HEAD response: status={resp.status}, Content-Length={cl!r}")
        encoding = resp.headers.get("Content-Encoding", "identity").strip().lower()
        if encoding != "identity":
            raise RuntimeError(f"Unexpected IPSW Content-Encoding: {encoding!r}")
        return int(cl)


def parse_zip_central_directory(cd_bytes: bytes) -> list[dict[str, Any]]:
    """Parse standard ZIP / ZIP64 central directory records into entry metadata."""
    entries: list[dict[str, Any]] = []
    pos = 0
    n = len(cd_bytes)
    while pos + 46 <= n:
        if cd_bytes[pos : pos + 4] != b"PK\x01\x02":
            break
        # Standard ZIP central directory record layout:
        # 0:sig(4) 10:method(2) 20:csize(4) 24:usize(4) 28:nlen(2) 30:elen(2) 32:clen(2) 42:lhoff(4)
        method = struct.unpack_from("<H", cd_bytes, pos + 10)[0]
        csize, usize = struct.unpack_from("<II", cd_bytes, pos + 20)
        name_len, extra_len, comment_len = struct.unpack_from("<HHH", cd_bytes, pos + 28)
        lhoff = struct.unpack_from("<I", cd_bytes, pos + 42)[0]
        name_start = pos + 46
        extra_start = name_start + name_len
        name = cd_bytes[name_start:extra_start].decode("utf-8", errors="replace")
        extra = cd_bytes[extra_start : extra_start + extra_len]
        # Parse ZIP64 extra field (tag 0x0001) if any 32-bit field is 0xFFFFFFFF
        if 0xFFFFFFFF in (csize, usize, lhoff):
            ep = 0
            while ep + 4 <= len(extra):
                etag, esz = struct.unpack_from("<HH", extra, ep)
                ep += 4
                if etag == 0x0001:
                    val_p = ep
                    if usize == 0xFFFFFFFF and val_p + 8 <= ep + esz:
                        usize = struct.unpack_from("<Q", extra, val_p)[0]
                        val_p += 8
                    if csize == 0xFFFFFFFF and val_p + 8 <= ep + esz:
                        csize = struct.unpack_from("<Q", extra, val_p)[0]
                        val_p += 8
                    if lhoff == 0xFFFFFFFF and val_p + 8 <= ep + esz:
                        lhoff = struct.unpack_from("<Q", extra, val_p)[0]
                    break
                ep += esz
        entries.append(
            {
                "name": name,
                "method": method,
                "csize": csize,
                "usize": usize,
                "lhoff": lhoff,
            }
        )
        pos = extra_start + extra_len + comment_len
    return entries


def _der_read(data: bytes, at: int) -> tuple[int, bytes, int]:
    if at + 2 > len(data):
        raise ValueError("Truncated DER")
    tag, size = data[at], data[at + 1]
    at += 2
    if size & 0x80:
        cnt = size & 0x7F
        if cnt == 0 or cnt > 4 or at + cnt > len(data):
            raise ValueError("Invalid DER length")
        size = int.from_bytes(data[at : at + cnt], "big")
        at += cnt
    if at + size > len(data):
        raise ValueError("DER exceeds buffer")
    return tag, data[at : at + size], at + size


def extract_im4p_payload(raw: bytes) -> bytes:
    tag, seq, _ = _der_read(raw, 0)
    if tag != 0x30:
        raise ValueError("Not an ASN.1 SEQUENCE (IM4P)")
    items: list[bytes] = []
    cur = 0
    while cur < len(seq):
        _, val, cur = _der_read(seq, cur)
        items.append(val)
    if len(items) < 4 or items[0] != b"IM4P":
        raise ValueError("Not a valid IM4P container")
    return items[3]


def fetch_apple_kernelcache(
    *,
    out_path: Path,
    ipsw_url: str,
    expected_sha256: str,
    progress: bool = False,
) -> dict[str, Any]:
    if out_path.is_file():
        cur = sha256_file(out_path)
        if not expected_sha256 or cur == expected_sha256.lower():
            return {"path": str(out_path), "sha256": cur, "cached": True}

    local = None if "://" in ipsw_url else Path(ipsw_url).expanduser()
    if local is not None and not local.is_file():
        raise FileNotFoundError(f"Local IPSW for {OS_BUILD} not found: {local}")
    emit_progress(progress, "apple_cache", f"读取 {OS_BUILD} IPSW 目录…", 0.15)
    total_len = local.stat().st_size if local is not None else _http_content_length(ipsw_url)

    def read_range(start: int, end: int, timeout: int = 60) -> bytes:
        if local is None:
            return _http_range(ipsw_url, start, end, timeout=timeout, total_length=total_len)
        if not 0 <= start <= end < total_len:
            raise RuntimeError(f"Invalid local IPSW byte range {start}-{end} (size={total_len})")
        with local.open("rb") as stream:
            stream.seek(start)
            data = stream.read(end - start + 1)
        if len(data) != end - start + 1:
            raise RuntimeError("Local IPSW changed or was truncated")
        return data

    tail_size = min(total_len, 256 * 1024)
    tail = read_range(total_len - tail_size, total_len - 1)

    # Locate EOCD (0x06054b50) and optional ZIP64 EOCD locator (0x07064b50)
    eocd_pos = tail.rfind(b"PK\x05\x06")
    if eocd_pos < 0:
        raise RuntimeError("ZIP EOCD not found in remote IPSW")
    cd_size, cd_off = struct.unpack_from("<II", tail, eocd_pos + 12)
    z64_loc = tail.rfind(b"PK\x06\x07", 0, eocd_pos)
    if z64_loc >= 0 and 0xFFFFFFFF in (cd_size, cd_off):
        z64_eocd_off = struct.unpack_from("<Q", tail, z64_loc + 8)[0]
        z64_buf = read_range(z64_eocd_off, z64_eocd_off + 55)
        if z64_buf[:4] != b"PK\x06\x06":
            raise RuntimeError("Invalid ZIP64 EOCD")
        cd_size, cd_off = struct.unpack_from("<QQ", z64_buf, 40)

    cd_bytes = read_range(cd_off, cd_off + cd_size - 1)
    entries = parse_zip_central_directory(cd_bytes)

    def fetch_entry(entry: dict[str, Any]) -> bytes:
        lh = read_range(entry["lhoff"], entry["lhoff"] + 29)
        if lh[:4] != b"PK\x03\x04":
            raise RuntimeError(f"Invalid local header for {entry['name']}")
        nlen, elen = struct.unpack_from("<HH", lh, 26)
        data_off = entry["lhoff"] + 30 + nlen + elen
        raw = read_range(data_off, data_off + entry["csize"] - 1, timeout=180)
        if entry["method"] == 0:
            return raw
        if entry["method"] == 8:
            import zlib
            return zlib.decompress(raw, -15)
        raise RuntimeError(f"Unsupported ZIP compression method {entry['method']} for {entry['name']}")

    bm_ent = next((e for e in entries if e["name"] == "BuildManifest.plist"), None)
    if bm_ent is None:
        raise RuntimeError("BuildManifest.plist not found in IPSW")
    manifest = plistlib.loads(fetch_entry(bm_ent))
    if local is not None and manifest.get("ProductBuildVersion") != OS_BUILD:
        raise RuntimeError(f"Local IPSW does not match macOS {OS_BUILD}")
    # Match the same k114cap Erase profile as build_shngroot.py. The
    # BuildManifest supplies the member path, independent of the pin value.
    kc_relpath = None
    first_path = None
    for ident in manifest.get("BuildIdentities", []):
        path = ident.get("Manifest", {}).get("KernelCache", {}).get("Info", {}).get("Path")
        first_path = first_path or path
        info = ident.get("Info", {})
        if info.get("DeviceClass") != "k114cap" or info.get("RestoreBehavior") != "Erase":
            continue
        chip = ident.get("ApChipID")
        board = ident.get("ApBoardID")
        try:
            chip = int(chip, 16) if isinstance(chip, str) else chip
            board = int(board, 16) if isinstance(board, str) else board
        except ValueError:
            continue
        if chip == 0x6050 and board == 0x04:
            if not path:
                raise RuntimeError("OPD2515 k114cap Erase identity has no KernelCache path")
            kc_relpath = path
            break
    if kc_relpath is None:
        if expected_sha256.lower() == DEFAULT_KERNELCACHE_PIN:
            raise RuntimeError("No OPD2515 k114cap Erase BuildIdentity found for the default KernelCache pin")
        # Preserve explicit alternate profiles and single-identity fixtures.
        kc_relpath = first_path
    if not kc_relpath:
        kc_ent = next((e for e in entries if e["name"].startswith("kernelcache.release.")), None)
    else:
        kc_ent = next((e for e in entries if e["name"] == kc_relpath), None)
    if kc_ent is None:
        raise RuntimeError(f"KernelCache entry not found in IPSW ({kc_relpath})")

    emit_progress(progress, "apple_cache", f"读取 {kc_ent['name']} ({kc_ent['csize'] // (1024*1024)} MiB)…", 0.50)
    im4p_raw = fetch_entry(kc_ent)
    payload = extract_im4p_payload(im4p_raw)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opd-kc-") as td:
        td_p = Path(td)
        packed = td_p / "kc.lzfse"
        decoded = td_p / "kc.raw"
        packed.write_bytes(payload)
        emit_progress(progress, "apple_cache", "使用 macOS 原生 compression_tool 解压 KernelCache…", 0.80)
        subprocess.run(
            ["/usr/bin/compression_tool", "-decode", "-a", "lzfse", "-i", str(packed), "-o", str(decoded)],
            check=True,
        )
        fat = decoded.read_bytes()
        if fat[:4] == b"\xca\xfe\xba\xbe":
            count = struct.unpack(">I", fat[4:8])[0]
            slices = [struct.unpack(">5I", fat[8 + 20 * i : 28 + 20 * i]) for i in range(count)]
            arm64 = [s for s in slices if s[0] == 0x0100000C]
            if len(arm64) != 1:
                raise RuntimeError("Expected single arm64 slice in FAT kernelcache")
            _, _, off, sz, _ = arm64[0]
            fat = fat[off : off + sz]
        if fat[:4] != b"\xcf\xfa\xed\xfe":
            raise RuntimeError("Decompressed kernelcache is not a 64-bit Mach-O")
        got_sha = hashlib.sha256(fat).hexdigest()
        if expected_sha256 and got_sha != expected_sha256.lower():
            raise RuntimeError(f"KernelCache SHA-256 mismatch: got {got_sha}, expected {expected_sha256}")
        tmp_out = out_path.with_suffix(".tmp")
        tmp_out.write_bytes(fat)
        tmp_out.replace(out_path)
        emit_progress(progress, "apple_cache", f"Apple {OS_BUILD} KernelCache 校验通过并已缓存", 1.0)
        return {"path": str(out_path), "sha256": got_sha, "size": len(fat), "cached": False}


def safe_extract_tarball(tar_path: Path, dst_dir: Path) -> None:
    """Safely extract a source tarball while rejecting path traversal, symlinks escaping root, and forbidden blobs."""
    dst_root = dst_dir.resolve()
    dst_root.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, "r:*") as tf:
        members = tf.getmembers()
        for m in members:
            norm = os.path.normpath(m.name).replace("\\", "/")
            if norm.startswith("/") or norm == ".." or norm.startswith("../") or "/../" in norm:
                raise ValueError(f"Tar-slip path traversal rejected: {m.name}")
            if m.isdev() or m.isfifo():
                raise ValueError(f"Special device/FIFO entry rejected: {m.name}")
            for fp in FORBIDDEN_TAR_PREFIXES:
                if norm == fp.rstrip("/") or norm.startswith(fp):
                    raise ValueError(f"Forbidden directory inside source tarball: {m.name}")
            target = (dst_root / norm).resolve()
            if target != dst_root and dst_root not in target.parents:
                raise ValueError(f"Target escapes extraction root: {m.name}")
            if m.issym() or m.islnk():
                link_target = (target.parent / m.linkname).resolve() if not os.path.isabs(m.linkname) else Path(m.linkname).resolve()
                if link_target != dst_root and dst_root not in link_target.parents:
                    raise ValueError(f"Symlink escapes extraction root: {m.name} -> {m.linkname}")
        # Extract one-by-one without trusting arbitrary setuid/setgid bits
        for m in members:
            if m.isdir():
                (dst_root / m.name).mkdir(parents=True, exist_ok=True)
            elif m.isfile():
                dest = dst_root / m.name
                dest.parent.mkdir(parents=True, exist_ok=True)
                src_f = tf.extractfile(m)
                if src_f is not None:
                    with src_f, dest.open("wb") as out_f:
                        shutil.copyfileobj(src_f, out_f)
                    os.chmod(dest, m.mode & 0o755)
            elif m.issym():
                dest = dst_root / m.name
                dest.parent.mkdir(parents=True, exist_ok=True)
                if dest.exists() or dest.is_symlink():
                    dest.unlink()
                os.symlink(m.linkname, dest)


def verify_built_os(out_dir: Path) -> None:
    """Require the root windows and Apple trust modules of the selected macOS build."""
    helper = _load_runtime_helper([Path(__file__).resolve().parent])
    if helper is None or getattr(helper, "OS_BUILD", None) != OS_BUILD:
        raise RuntimeError(f"Runtime helper does not support the selected macOS build {OS_BUILD}")
    vroot = (out_dir / "kernel.macho.vroot").read_bytes()
    if helper.compute_root_content_sha256_from_bundle(vroot) != helper.PINNED_ROOT_CONTENT_SHA256:
        raise ValueError(f"Built root windows do not match {OS_BUILD}")
    trust = out_dir / "kernel.macho.trustcache"
    helper.validate_trust_bundle(trust)
    modules = helper._trust_modules(trust)
    if len(modules) <= len(helper.PINNED_IPSW_TRUSTCACHES):
        raise ValueError("Built trust cache is missing Apple or owner modules")
    for (name, expected), module in zip(helper.PINNED_IPSW_TRUSTCACHES, modules):
        if hashlib.sha256(module).hexdigest() != expected:
            raise ValueError(f"Built {name} trust cache does not match {OS_BUILD}")


def extract_payloads_from_fat32(payload_img: Path, out_dir: Path, scripts_dir: Path | None = None) -> tuple[str, list[dict[str, Any]]]:
    """Extract the 5 ESP payload files + kernel_args directly from UniXNU's FAT32 payload.img."""
    result = _read_payloads(payload_img, out_dir, scripts_dir)
    verify_built_os(out_dir)
    return result


def _read_payloads(payload_img: Path, out_dir: Path, scripts_dir: Path | None = None) -> tuple[str, list[dict[str, Any]]]:
    out_dir.mkdir(parents=True, exist_ok=True)
    search_dirs = [d for d in (scripts_dir, Path(__file__).resolve().parent) if d and d.is_dir()]
    for d in search_dirs:
        if str(d) not in sys.path:
            sys.path.insert(0, str(d))
    import prepare_esp_upgrade as peu  # type: ignore

    embedded_toml = peu.extract_from_fat32(payload_img, out_dir)
    kernel_args = peu.parse_xnu_args(embedded_toml)
    if len(kernel_args.encode("utf-8")) > 1000:
        raise ValueError("Kernel boot arguments exceed 1000 bytes")

    components: list[dict[str, Any]] = []
    for name in PAYLOAD_FILES:
        fp = out_dir / name
        if not fp.is_file():
            raise RuntimeError(f"Locally built payload.img missing expected payload: {name}")
        suffix = name[len("kernel.macho") :]
        components.append(
            {
                "id": name,
                "esp_relpath": f"Payloads/kernel-next.macho{suffix}",
                "stable_relpath": f"Payloads/kernel-stable.macho{suffix}",
                "local_path": str(fp),
                "size": fp.stat().st_size,
                "sha256": sha256_file(fp),
                "required": True,
            }
        )
    return kernel_args, components


def extract_payloads_from_bootimg(boot_img: Path, out_dir: Path, scripts_dir: Path | None = None) -> tuple[str, list[dict[str, Any]]]:
    """Extract the 5 ESP payload files + kernel_args from a locally built Android boot.img v0."""
    out_dir.mkdir(parents=True, exist_ok=True)
    search_dirs = [d for d in (scripts_dir, Path(__file__).resolve().parent) if d and d.is_dir()]
    for d in search_dirs:
        if str(d) not in sys.path:
            sys.path.insert(0, str(d))
    import prepare_esp_upgrade as peu  # type: ignore

    with tempfile.TemporaryDirectory(prefix="opd-local-extract-") as td:
        td_p = Path(td)
        img = boot_img
        if boot_img.name.lower().endswith(".zst"):
            img = td_p / "boot.img"
            subprocess.run(["zstd", "-d", "-f", str(boot_img), "-o", str(img)], check=True)
        rd = td_p / "payload.fat32.img"
        rd.write_bytes(peu.extract_ramdisk_bytes(img))
        return _read_payloads(rd, out_dir, scripts_dir)


def ensure_defconfig(
    unixnu_dir: Path,
    source_tarball: Path,
    local_toml: Path,
    env: dict[str, str],
    progress: bool,
) -> None:
    """Reuse defconfig only for the same verified source and generated config."""
    config_path = unixnu_dir / RUNTIME_REL.parent / ".config"
    stamp = config_path.parent / "tree" / ".ota_defconfig_sha"

    # The complete source archive covers board.toml, the board defconfig, local
    # SoC profile fragments and feed definitions without duplicating UniXNU's
    # profile resolution logic. The checkout revision covers upstream fragments.
    fingerprint = None
    if (unixnu_dir / ".git").exists():
        revision = subprocess.run(["git", "-C", str(unixnu_dir), "rev-parse", "HEAD"],
                                  capture_output=True, text=True, check=False)
        status = subprocess.run(["git", "-C", str(unixnu_dir), "status", "--porcelain", "--untracked-files=no"],
                                capture_output=True, text=True, check=False)
        # A locally modified upstream profile is not described by its HEAD, so
        # do not cache such a checkout (or one whose state cannot be determined).
        head = revision.stdout.strip()
        if revision.returncode == 0 and head and status.returncode == 0 and not status.stdout.strip():
            inputs = [sha256_file(source_tarball), head, sha256_file(local_toml)]
            fingerprint = hashlib.sha256("\n".join(inputs).encode("utf-8")).hexdigest()

    if fingerprint is not None and config_path.is_file() and config_path.stat().st_size > 0:
        try:
            cached = json.loads(stamp.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            cached = None
        if cached == {"inputs": fingerprint, "config_sha256": sha256_file(config_path)}:
            return

    # Invalidate the old successful run before invoking defconfig. If the command
    # fails after writing part of .config, a retry must configure again.
    stamp.unlink(missing_ok=True)
    emit_progress(progress, "local_build", "配置 UniXNU defconfig 与驱动源码树…", 0.38)
    subprocess.run(["./unixnu", "defconfig", "opd2515_macos_defconfig", "--os", OS_PROFILE],
                   cwd=str(unixnu_dir), env=env, check=True)
    if not config_path.is_file() or config_path.stat().st_size == 0:
        raise RuntimeError(f"UniXNU defconfig did not generate a nonempty .config ({config_path})")
    if fingerprint is not None:
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(json.dumps({"inputs": fingerprint, "config_sha256": sha256_file(config_path)}) + "\n",
                         encoding="utf-8")


_C_LOCALE_STAMP = re.compile(
    rb"Kernel Version [0-9.]+: (?:Sun|Mon|Tue|Wed|Thu|Fri|Sat) "
    rb"(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) [ 0-9][0-9] [0-9:]{8} [^ ]+ [0-9]{4};"
)


# Patch directories under board/opd2515 and the checkouts under work/UniXNU they go into, as in scripts/setup_build.sh.
SOURCE_PATCHES = (
    ("unixnu-patches", "UniXNU", Path(".")),
    ("adrenometal-patches", "AdrenoMetal", adrenometal_patches.SUBMODULE),
)
# workspace/<this>/<patch directory> holds a copy of every patch this builder put into that working tree and has not taken
# out, so the next build can take out exactly those after this source tree is gone; patches HEAD already contains are not
# recorded. A copy is <patch>.pending from just before its patch is applied until it is, <patch> while the patch is in the
# tree, and <patch>.reverting from just before the patch is taken out until it is out, so at any moment every patch the
# tree may carry has a copy, and the suffix says which step an interrupted build was in. The directory exists once a
# checkout is recorded; a checkout without one was patched by setup_build.sh outside init_builder.
APPLIED_PATCHES_REL = Path("applied-patches")
PENDING_SUFFIX = ".pending"
REVERTING_SUFFIX = ".reverting"


def _same_patches(first: list[Path], second: list[Path]) -> bool:
    return ([p.name for p in first] == [p.name for p in second]
            and all(a.read_bytes() == b.read_bytes() for a, b in zip(first, second)))


def _recorded(record: Path) -> list[Path]:
    """The record's copies in the order their patches were applied, pending and reverting ones included."""
    if not record.is_dir():
        return []
    return sorted(p for p in record.iterdir()
                  if p.name.endswith((".patch", ".patch" + PENDING_SUFFIX, ".patch" + REVERTING_SUFFIX)))


def _patch_name(copy: Path) -> str:
    return copy.name.removesuffix(PENDING_SUFFIX).removesuffix(REVERTING_SUFFIX)


def _git_out(checkout: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", "-C", str(checkout), *args], capture_output=True, text=True, check=False)


def _restore_commands(checkout: Path, paths: set[str]) -> list[str]:
    """Shell commands that put `paths` of `checkout` back to HEAD: tracked files checked out, the others removed."""
    tracked = sorted(p for p in paths if _git_out(checkout, "cat-file", "-e", f"HEAD:{p}").returncode == 0)
    others = sorted(paths - set(tracked))
    commands = []
    if tracked:
        commands.append(shlex.join(["git", "-C", str(checkout), "checkout", "HEAD", "--", *tracked]))
    if others:
        commands.append(shlex.join(["rm", "-f", "--", *(str(checkout / p) for p in others)]))
    return commands


RECOVERY_HEADER = ("To recover, run these commands as the user that runs the build (root for the updater), then start the "
                   "OTA again:")


def _with_recovery(message: str, commands: list[str]) -> str:
    return (f"{message}\n{RECOVERY_HEADER}\n" + "\n".join(f"  {c}" for c in commands))


def _take_out_recorded(checkout: Path, record: Path, label: str) -> None:
    """Take the recorded patches out of `checkout`, last first. Each copy is renamed to <patch>.reverting before the
    tree changes and dropped once its patch is out (see APPLIED_PATCHES_REL). Whatever its suffix, a copy whose paths
    match HEAD, or whose patch HEAD contains, is only dropped; an applied patch is taken out; a patch that each touched
    file carries either whole or not at all (an apply or take-out cut short, or a pending copy whose patch never went in)
    loses the part that is there. A patch the tree carries in any other way stops the build with recovery commands."""
    entries = _recorded(record)
    for index in range(len(entries) - 1, -1, -1):
        entry = entries[index]
        name = _patch_name(entry)
        reverting = record / (name + REVERTING_SUFFIX)
        changed = adrenometal_patches.changed_paths(checkout)
        if not adrenometal_patches.touched_paths(entry) & changed or adrenometal_patches.in_head(checkout, entry):
            entry.unlink()
            continue
        if adrenometal_patches.is_applied(checkout, entry):
            os.replace(entry, reverting)
            adrenometal_patches.revert_patch(checkout, reverting, label, name=name)
            reverting.unlink()
            continue
        split = adrenometal_patches.split_by_path(checkout, entry)
        if split is not None:
            present, _absent = split
            os.replace(entry, reverting)
            adrenometal_patches.revert_part(checkout, reverting, present)
            if present:
                print(f"  {label} patch {name}: partly in the tree ({', '.join(sorted(present))}), taken out")
            reverting.unlink()
            continue
        remaining = entries[:index + 1]
        paths = set().union(*(adrenometal_patches.touched_paths(p) for p in remaining)) & changed
        raise adrenometal_patches.PatchStateError(_with_recovery(
            f"{label} patch {name} cannot be taken out of {checkout}: the files it changed were changed again "
            f"({', '.join(sorted(paths))}).",
            _restore_commands(checkout, paths) + [shlex.join(["rm", "-rf", "--", str(record)])]))


def _paths_in_the_way(checkout: Path, dest: str) -> set[str]:
    """Changes in the working tree of `checkout` that stop git from checking out `dest`: modified or deleted files that
    differ between HEAD and `dest`, and untracked files `dest` tracks. Without `dest` at hand, every change counts."""
    entries = adrenometal_patches.status_entries(
        checkout, ["status", "--porcelain=v1", "-z", "--untracked-files=all", "--ignore-submodules=all"])
    if not entries:
        return set()
    if _git_out(checkout, "rev-parse", "--verify", "--quiet", f"{dest}^{{commit}}").returncode:
        return {path for path, _tracked in entries}
    differing = set(filter(None, _git_out(checkout, "diff", "--name-only", "-z", "HEAD", dest).stdout.split("\0")))
    at_dest = set(filter(None, _git_out(checkout, "ls-tree", "-r", "-z", "--name-only", dest).stdout.split("\0")))
    return {path for path, tracked in entries if path in (differing if tracked else at_dest)}


def take_out_source_patches(unixnu_dir: Path, board: Path, workspace: Path, unixnu_commit: str = "") -> None:
    """Before git moves a checkout to another commit (UniXNU to `unixnu_commit`, drivers/AdrenoMetal to the gitlink there),
    or when the source brings other patches than the recorded ones, take the recorded patches out, so that neither
    `git checkout` nor `submodule update` meets files a patch changed or created. A checkout without a record loses the
    source's own patches that are in its working tree. A checkout that is to move and still has changes in the way stops
    the build, before anything is checked out, with the commands that put those files back."""
    target = ""
    blocked: list[str] = []
    recovery: list[str] = []
    if unixnu_commit and (unixnu_dir / ".git").exists():
        target = _git_out(unixnu_dir, "rev-parse", "--verify", f"{unixnu_commit}^{{commit}}").stdout.strip()
    for name, label, rel in SOURCE_PATCHES:
        checkout = unixnu_dir / rel
        record = workspace / APPLIED_PATCHES_REL / name
        if not (checkout / ".git").exists():
            shutil.rmtree(record, ignore_errors=True)
            continue
        dest = ""
        if target:
            dest = target if rel == Path(".") else _git_out(unixnu_dir, "rev-parse", f"{target}:{rel}").stdout.strip()
            if dest == _git_out(checkout, "rev-parse", "HEAD").stdout.strip():
                dest = ""
        current = [p for p in adrenometal_patches.patches(board / name)
                   if not adrenometal_patches.in_head(checkout, p)]
        if record.is_dir():
            if dest or not _same_patches(_recorded(record), current):
                _take_out_recorded(checkout, record, label)
        elif dest:
            for patch in reversed(current):
                if adrenometal_patches.in_working_tree(checkout, patch):
                    adrenometal_patches.revert_patch(checkout, patch, label)
        in_the_way = _paths_in_the_way(checkout, dest) if dest else set()
        if in_the_way:
            blocked.append(f"{checkout} cannot move to {dest[:12]}: its working tree has changes that no recorded patch "
                           f"accounts for ({', '.join(sorted(in_the_way))}).")
            recovery += _restore_commands(checkout, in_the_way)
    if blocked:
        raise adrenometal_patches.PatchStateError(_with_recovery("\n".join(blocked), recovery))


def record_applied_patches(unixnu_dir: Path, board: Path, workspace: Path) -> None:
    """Record the patches of `board` that setup_build.sh left in the working trees on top of HEAD."""
    for name, _label, rel in SOURCE_PATCHES:
        checkout = unixnu_dir / rel
        if not (checkout / ".git").exists():
            continue
        record = workspace / APPLIED_PATCHES_REL / name
        record.mkdir(parents=True, exist_ok=True)
        for patch in adrenometal_patches.patches(board / name):
            if adrenometal_patches.in_working_tree(checkout, patch):
                shutil.copyfile(patch, record / patch.name)


def _reset_commands(checkout: Path, record: Path, patch_dir: Path) -> list[str]:
    """Commands that put `checkout` back to HEAD, apart from submodules and untracked files no patch touches (build
    products), and drop its record, so the next build applies the source's patches to HEAD."""
    patch_files = adrenometal_patches.patches(patch_dir) + _recorded(record)
    touched = set().union(*(adrenometal_patches.touched_paths(p) for p in patch_files)) if patch_files else set()
    entries = adrenometal_patches.status_entries(
        checkout, ["status", "--porcelain=v1", "-z", "--untracked-files=all", "--ignore-submodules=all"])
    paths = {path for path, tracked in entries if tracked or path in touched}
    return _restore_commands(checkout, paths) + [shlex.join(["rm", "-rf", "--", str(record)])]


def apply_source_patches(unixnu_dir: Path, board: Path, workspace: Path) -> None:
    """Apply board/opd2515/unixnu-patches and adrenometal-patches of the source being built, as setup_build.sh does: a
    patch already present is left as it is. Each patch is recorded before it is applied (see APPLIED_PATCHES_REL); one
    that HEAD contains is not recorded. Afterwards each working tree must be HEAD with exactly these patches on its
    tracked files and the files the patches touch. A patch that does not apply, or any other change there (an edited
    file, another version of a patch, a patch the source no longer carries), stops the build with PatchStateError and
    the commands that put the checkout back to HEAD."""
    blocked: list[str] = []
    recovery: list[str] = []
    for name, label, rel in SOURCE_PATCHES:
        checkout = unixnu_dir / rel
        if not (checkout / ".git").exists():
            continue
        record = workspace / APPLIED_PATCHES_REL / name
        record.mkdir(parents=True, exist_ok=True)
        in_tree: list[Path] = []
        try:
            for patch in adrenometal_patches.patches(board / name):
                pending = record / (patch.name + PENDING_SUFFIX)
                shutil.copyfile(patch, pending)
                try:
                    outcome = adrenometal_patches.apply_patch(checkout, patch, label)
                except adrenometal_patches.PatchStateError:
                    pending.unlink()
                    raise
                if outcome == "committed":
                    pending.unlink()
                else:
                    os.replace(pending, record / patch.name)
                    in_tree.append(patch)
        except adrenometal_patches.PatchStateError as error:
            blocked.append(f"{error}")
            recovery += _reset_commands(checkout, record, board / name)
            continue
        wrong = adrenometal_patches.unexpected_paths(checkout, in_tree)
        if wrong:
            blocked.append(f"{checkout} has changes that {name} of the source does not make: {', '.join(sorted(wrong))}.")
            recovery += _reset_commands(checkout, record, board / name)
    if blocked:
        raise adrenometal_patches.PatchStateError(_with_recovery("\n".join(blocked), recovery))


def drop_localized_version_stamp(unixnu_dir: Path) -> None:
    """make never refreshes version.c for a locale change; ArmDTPlatform parses only the C-locale date."""
    for path in (unixnu_dir / RUNTIME_REL.parent / "tree/build/xnu/ios-obj").glob("*/version.c"):
        if not _C_LOCALE_STAMP.search(path.read_bytes()):
            path.unlink()


def build_from_source_tarball(
    *,
    source_tarball: Path,
    camera_kit: Path | None = None,
    workspace: Path,
    out_dir: Path,
    unixnu_commit: str = "",
    release: str = "",
    git_sha: str = "",
    progress: bool = False,
) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    emit_progress(progress, "local_build", "安全解包已验签的开源源码包…", 0.28)
    src_stage = workspace / "src" / "current"
    if src_stage.exists():
        shutil.rmtree(src_stage)
    safe_extract_tarball(source_tarball, src_stage)

    # Support optional single top-level directory inside tarball
    entries = [p for p in src_stage.iterdir() if not p.name.startswith(".")]
    src_root = entries[0] if len(entries) == 1 and entries[0].is_dir() and (entries[0] / "board").is_dir() else src_stage

    mock_cmd = os.environ.get("OPD_OTA_BUILDER_MOCK_CMD", "").strip()
    if mock_cmd:
        emit_progress(progress, "local_build", "执行本机增量编译与本地 XnuPrelink…", 0.45)
        mock_img = out_dir / "local-built.img"
        env = dict(os.environ)
        env["OPD_OTA_SRC_ROOT"] = str(src_root)
        env["OPD_OTA_WORKSPACE"] = str(workspace)
        env["OPD_OTA_OUT_IMG"] = str(mock_img)
        if release:
            env["OPD_BUILD_RELEASE"] = release
        if git_sha:
            env["OPD_BUILD_SHA"] = git_sha[:8]
        subprocess.run(mock_cmd, shell=True, check=True, env=env)
        emit_progress(progress, "local_build", "解包本机构建内核与载荷并校验 SHA-256…", 0.58)
        kernel_args, components = extract_payloads_from_bootimg(mock_img, out_dir, src_root / "scripts")
        mock_img.unlink(missing_ok=True)
    else:
        # Symlink shared work/, inputs/, out/ into extracted source tree so incremental caches persist
        for sub in ("work", "inputs", "out"):
            ws_sub = workspace / sub
            ws_sub.mkdir(parents=True, exist_ok=True)
            link = src_root / sub
            if link.is_symlink() or link.exists():
                if link.is_symlink() or link.is_file():
                    link.unlink()
                else:
                    shutil.rmtree(link)
            os.symlink(ws_sub, link)

        llvm_bin = discover_llvm_bin(workspace)
        if llvm_bin is None:
            raise RuntimeError("LLVM toolchain (clang/lld-link/llvm-lib/llvm-rc/llvm-objdump) not found")
        dtc_bin = discover_dtc(workspace)
        if dtc_bin is None:
            raise RuntimeError("Device Tree Compiler (dtc) not found")

        unixnu_dir = workspace / "work" / "UniXNU"
        board_dir = src_root / "board" / "opd2515"
        if unixnu_commit and (unixnu_dir / ".git").exists():
            cur_head = subprocess.run(
                ["git", "-C", str(unixnu_dir), "rev-parse", "HEAD"],
                capture_output=True, text=True, check=False,
            ).stdout.strip()
            moving = not cur_head.startswith(unixnu_commit)
            if moving:
                emit_progress(progress, "local_build", f"同步 UniXNU 工作区至 {unixnu_commit[:8]}…", 0.34)
                has_local = subprocess.run(
                    ["git", "-C", str(unixnu_dir), "rev-parse", "--verify", f"{unixnu_commit}^{{commit}}"],
                    capture_output=True, check=False,
                ).returncode == 0
                if not has_local:
                    subprocess.run(["git", "-C", str(unixnu_dir), "fetch", "origin", "opd2515"], check=True)
            take_out_source_patches(unixnu_dir, board_dir, workspace, unixnu_commit)
            if moving:
                subprocess.run(["git", "-C", str(unixnu_dir), "checkout", unixnu_commit], check=True)
            # HEAD moves before the submodules do, so a matching HEAD does not prove that an interrupted sync finished.
            # The build uses the pinned sources: a submodule checked out at another commit is moved back as well.
            subprocess.run(["git", "-C", str(unixnu_dir), "submodule", "update", "--init", "--recursive"], check=True)
        else:
            take_out_source_patches(unixnu_dir, board_dir, workspace)
        emit_progress(progress, "local_build", "打上源码自带的 UniXNU 与 AdrenoMetal 补丁…", 0.35)
        apply_source_patches(unixnu_dir, board_dir, workspace)

        # Ensure unixnu.local.toml points at this extracted src_root + detected LLVM + local runtime payloads,
        # and the matching kernelcache is linked where UniXNU expects it.
        local_toml = write_unixnu_local_toml(workspace, src_root / "board" / "opd2515", llvm_bin)
        if ensure_kernelcache_link(workspace) is None:
            raise RuntimeError(f"Apple {OS_BUILD} kernelcache.decompressed missing in builder workspace")
        # Keep the verified-root owner key in this profile across OTA rebuilds.
        ensure_workspace_root_policies(unixnu_dir, [src_root / "scripts"])

        env = dict(os.environ)
        env.pop("SDKROOT", None)
        env["LC_ALL"] = "C"
        env["OPD2515_REQUIRE_GPU_FW"] = "1"
        path_parts = [str(llvm_bin), str(dtc_bin.parent), env.get("PATH", "/usr/bin:/bin:/usr/sbin:/sbin")]
        env["PATH"] = ":".join(dict.fromkeys(p for p in path_parts if p))
        if release:
            env["OPD_BUILD_RELEASE"] = release
        if git_sha:
            env["OPD_BUILD_SHA"] = git_sha[:8]

        ensure_defconfig(unixnu_dir, source_tarball, local_toml, env, progress)
        drop_localized_version_stamp(unixnu_dir)
        emit_progress(progress, "local_build", "核对图形驱动版本，按需重建 AdrenoMetal 与信任缓存…", 0.41)
        gpu_stage = out_dir.resolve() / "runtime"
        gpu_stage.mkdir(exist_ok=True)
        gpu_args = [sys.executable, str(Path(__file__).with_name("prepare_runtime_inputs.py")),
                    "--unixnu", str(unixnu_dir), "ota-gpu", "--stage", str(gpu_stage),
                    "--board", str(src_root / "board/opd2515")]
        if camera_kit:
            gpu_args.extend(["--camera-kit", str(camera_kit)])
        subprocess.run(gpu_args, env=env, check=True)

        emit_progress(progress, "local_build", "本机 8 核增量编译驱动并执行纯 Python XnuPrelink…", 0.45)
        subprocess.run(["./unixnu", "kernel", "--os", OS_PROFILE], cwd=str(unixnu_dir), env=env, check=True)
        emit_progress(progress, "local_build", "打包 FAT32 载荷并执行 Gate A 二进制安全审计…", 0.56)
        # Keep XNU timestamps in C and give Darwin mtools a UTF-8 FAT label.
        payload_env = dict(env, LC_ALL="en_US.UTF-8" if sys.platform == "darwin" else "C")
        subprocess.run(["./unixnu", "payload", "--os", OS_PROFILE, "--gpu-addon", str(gpu_stage / "gpu.bin"),
                        "--owner-trust-cache", str(gpu_stage / "trust.bundle")],
                       cwd=str(unixnu_dir), env=payload_env, check=True)

        audit_py = src_root / "scripts" / "preflight_audit.py"
        if audit_py.is_file():
            if "--gate-a-only" in audit_py.read_text(encoding="utf-8", errors="ignore"):
                subprocess.run([sys.executable, str(audit_py), "--gate-a-only"], cwd=str(src_root), env=env, check=True)
            else:
                # Backward-compatible Gate A invocation for earlier source tarballs (e.g. v0.5.0 / v0.5.1)
                gate_a_cmd = (
                    "import importlib.util, sys; "
                    f"spec = importlib.util.spec_from_file_location('pfa', {str(audit_py)!r}); "
                    "m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); "
                    "errs = m.gate_a_binary_audit(); "
                    "sys.exit(1 if errs else 0)"
                )
                subprocess.run([sys.executable, "-c", gate_a_cmd], cwd=str(src_root), env=env, check=True)

        payload_img = unixnu_dir / PAYLOAD_IMG_REL
        if not payload_img.is_file():
            raise RuntimeError(f"Local build did not produce payload.img ({payload_img})")

        emit_progress(progress, "local_build", "提取本机编译的 5 项内核载荷并计算 SHA-256…", 0.60)
        kernel_args, components = extract_payloads_from_fat32(payload_img, out_dir, src_root / "scripts")

    result = {
        "ok": True,
        "kernel_args": kernel_args,
        "components": components,
    }
    (out_dir / "local-build-result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    emit_progress(progress, "local_build", "本机编译完成，准备写入 p17 next 槽位…", 0.64)
    return result


def init_builder(
    *,
    workspace: Path,
    repo_dir: Path | None,
    fw_dir: Path | None,
    esp_dir: Path | None,
    runtime_dir: Path | None,
    ipsw_url: str,
    kc_pin: str,
    skip_clone: bool,
    skip_kernelcache: bool,
) -> dict[str, Any]:
    workspace.mkdir(parents=True, exist_ok=True)
    for sub in ("work", "inputs/gpu-firmware", "inputs/wifi-bdf", "out", "apple-cache"):
        (workspace / sub).mkdir(parents=True, exist_ok=True)

    # Import user-extracted firmware if supplied or present in standard locations
    fw_sources = [d for d in (fw_dir, Path("/Users/macos/Library/Firmware"), repo_dir / "inputs" if repo_dir else None) if d and d.is_dir()]
    fw_targets = {
        "gen80900_gmu.bin": workspace / "inputs" / "gpu-firmware" / "gen80900_gmu.bin",
        "gen80900_sqe.fw": workspace / "inputs" / "gpu-firmware" / "gen80900_sqe.fw",
        "gen80900_zap.mbn": workspace / "inputs" / "gpu-firmware" / "gen80900_zap.mbn",
        "bdwlan.elf": workspace / "inputs" / "wifi-bdf" / "bdwlan.elf",
        "regdb.bin": workspace / "inputs" / "wifi-bdf" / "regdb.bin",
    }
    imported: list[str] = []
    for fname, dst in fw_targets.items():
        if dst.is_file():
            continue
        for src_root in fw_sources:
            for cand in (src_root / fname, src_root / "gpu-firmware" / fname, src_root / "wifi-bdf" / fname):
                if cand.is_file():
                    _import_builder_input(cand, dst)
                    imported.append(fname)
                    break
            if dst.is_file():
                break

    if not skip_clone and not (workspace / "work" / "UniXNU" / "unixnu").is_file():
        if repo_dir and (repo_dir / "scripts" / "setup_build.sh").is_file():
            subprocess.run(["bash", str(repo_dir / "scripts" / "setup_build.sh"), "--work-dir", str(workspace / "work")], check=True)
            record_applied_patches(workspace / "work" / "UniXNU", repo_dir / "board" / "opd2515", workspace)
        else:
            subprocess.run(
                ["git", "clone", "--branch", "opd2515", "--recurse-submodules",
                 "https://github.com/GuangYiDing/UniXNU.git", str(workspace / "work" / "UniXNU")],
                check=True,
            )

    # Import runtime payloads (gpu-addon, owner-trust-gpu, data seed) from --runtime-dir or mounted --esp-dir
    rt_dst = workspace / "work" / "UniXNU" / RUNTIME_REL
    rt_dst.mkdir(parents=True, exist_ok=True)
    imported_runtime: list[str] = []
    # Reuse an installed seed. For a new workspace preserve the selected runtime filename.
    seed = _sized_data_seed(rt_dst)
    if seed is None and runtime_dir is not None:
        seed = _sized_data_seed(runtime_dir)
    data_entry = (seed.name, (seed.name,)) if seed else (
        "data-306g.dbr", ("data-306g.dbr", "data-ram2g.dbr", "EFI/UniXNU/Payloads/scratch-data.img", "Payloads/scratch-data.img")
    )
    rt_map = [
        ("opd2515-gpu-addon.bin", ("opd2515-gpu-addon.bin", "EFI/UniXNU/Payloads/kernel-stable.macho.gpuaddon", "Payloads/kernel-stable.macho.gpuaddon")),
        ("opd2515-owner-trust-gpu.bundle", ("opd2515-owner-trust-gpu.bundle", "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache", "Payloads/kernel-stable.macho.trustcache")),
        data_entry,
    ]
    rt_sources = [d for d in (runtime_dir, esp_dir) if d and d.is_dir()]
    for dst_name, rel_cands in rt_map:
        dst_p = rt_dst / dst_name
        if dst_p.is_file():
            continue
        for src_base in rt_sources:
            for rel_c in rel_cands:
                cand = src_base / rel_c
                if cand.is_file():
                    _import_builder_input(cand, dst_p)
                    imported_runtime.append(dst_name)
                    break
            if dst_p.is_file():
                break

    # The camera record of --runtime-dir and the OPDCameras installed here go into the camera record next to the
    # imported trust bundle (the ESP holds no camera record).
    camera_warnings: list[str] = []
    if (rt_dst / "opd2515-owner-trust-gpu.bundle").is_file():
        helper = _load_runtime_helper([Path(__file__).resolve().parent, repo_dir / "scripts" if repo_dir else None,
                                       Path("/Applications/OPDTouchControl.app/Contents/Resources/ota")])
        if not hasattr(helper, "opd_camera_executable"):
            camera_warnings.append("prepare_runtime_inputs.py cannot record cameras; the installed OPDCamera is not recorded")
        else:
            record_src = runtime_dir / helper.CAMERA_TRUST_RECORD if runtime_dir else None
            camera_records = [record_src] if record_src is not None and record_src.is_file() else []
            camera_warnings = record_installed_cameras(rt_dst, helper, installed_cameras(), camera_records)
    for warning in camera_warnings:
        print(f"WARNING: {warning}", file=sys.stderr)

    kc_info: dict[str, Any] | None = None
    if not skip_kernelcache:
        kc_out = workspace / APPLE_CACHE_REL / "kernelcache.decompressed"
        kc_info = fetch_apple_kernelcache(out_path=kc_out, ipsw_url=ipsw_url, expected_sha256=kc_pin)
    ensure_kernelcache_link(workspace)

    llvm_bin = discover_llvm_bin(workspace)
    if llvm_bin and (workspace / "work" / "UniXNU").is_dir():
        dev_dir = (repo_dir / "board" / "opd2515") if (repo_dir and (repo_dir / "board" / "opd2515").is_dir()) else (workspace / "src" / "current" / "board" / "opd2515")
        write_unixnu_local_toml(workspace, dev_dir, llvm_bin)

    root_policy_info: dict[str, Any] | None = None
    if (workspace / "work" / "UniXNU").is_dir():
        root_policy_info = ensure_workspace_root_policies(
            workspace / "work" / "UniXNU",
            [
                (repo_dir / "scripts") if repo_dir else None,
                Path(__file__).resolve().parent,
                Path("/Applications/OPDTouchControl.app/Contents/Resources/ota"),
            ],
        )

    pins_dir = (repo_dir / "board" / "opd2515" / "configs") if repo_dir else None
    status = check_builder(workspace, pins_dir)
    status["imported_firmware"] = imported
    status["imported_runtime"] = imported_runtime
    status["camera_warnings"] = camera_warnings
    if kc_info:
        status["kernelcache"] = kc_info
    if root_policy_info:
        status["root_policies"] = {
            "trusted_key_sha256": root_policy_info.get("trusted_key_sha256", ""),
            "root_content_sha256": root_policy_info.get("root_content_sha256", ""),
        }
    return status


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 compliant self-hosted OTA local builder")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_chk = sub.add_parser("check", help="Check local builder readiness")
    p_chk.add_argument("--workspace", type=Path, default=Path(os.environ.get("OPD_OTA_BUILDER_ROOT") or str(DEFAULT_WORKSPACE)))
    p_chk.add_argument("--pins-dir", type=Path, default=None)
    p_chk.add_argument("--json", action="store_true")

    p_kc = sub.add_parser("fetch-kernelcache", help="Read and verify the selected kernelcache from a local IPSW or Apple CDN")
    p_kc.add_argument("--out", type=Path, required=True)
    p_kc.add_argument("--ipsw-url", default=DEFAULT_IPSW_URL)
    p_kc.add_argument("--pin", default=DEFAULT_KERNELCACHE_PIN)
    p_kc.add_argument("--progress-ndjson", action="store_true")

    p_init = sub.add_parser("init", help="Initialize local self-hosted OTA builder workspace")
    p_init.add_argument("--workspace", type=Path, default=Path(os.environ.get("OPD_OTA_BUILDER_ROOT") or str(DEFAULT_WORKSPACE)))
    p_init.add_argument("--repo-dir", type=Path, default=None)
    p_init.add_argument("--fw-dir", type=Path, default=None)
    p_init.add_argument("--esp-dir", type=Path, default=None, help="Mounted p17 ESP directory to import gpuaddon/trustcache/data seed")
    p_init.add_argument("--runtime-dir", type=Path, default=None, help="Existing UniXNU runtime/ directory with gpuaddon/trustcache/dbr")
    p_init.add_argument("--ipsw-url", default=DEFAULT_IPSW_URL)
    p_init.add_argument("--pin", default=DEFAULT_KERNELCACHE_PIN)
    p_init.add_argument("--skip-clone", action="store_true")
    p_init.add_argument("--skip-kernelcache", action="store_true")
    p_init.add_argument("--json", action="store_true")

    p_bld = sub.add_parser("build", help="Extract verified source tarball and build local ESP kernel payloads")
    p_bld.add_argument("--camera-kit", type=Path)
    p_bld.add_argument("--source-tarball", type=Path, required=True)
    p_bld.add_argument("--workspace", type=Path, default=Path(os.environ.get("OPD_OTA_BUILDER_ROOT") or str(DEFAULT_WORKSPACE)))
    p_bld.add_argument("--out-dir", type=Path, required=True)
    p_bld.add_argument("--unixnu-commit", default="")
    p_bld.add_argument("--release", default="")
    p_bld.add_argument("--git-sha", default="")
    p_bld.add_argument("--progress-ndjson", action="store_true")
    p_bld.add_argument("--json", action="store_true")

    args = ap.parse_args()
    if args.cmd in ("fetch-kernelcache", "init", "build"):
        keep_awake()

    if args.cmd == "check":
        res = check_builder(args.workspace, args.pins_dir)
        if args.json:
            print(json.dumps(res, ensure_ascii=False, indent=2))
        else:
            print(f"ready={int(res['ready'])} workspace={res['workspace']} detail={res['detail']}")
        return 0 if res["ready"] else 1

    if args.cmd == "fetch-kernelcache":
        res = fetch_apple_kernelcache(
            out_path=args.out,
            ipsw_url=args.ipsw_url,
            expected_sha256=args.pin,
            progress=args.progress_ndjson,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    if args.cmd == "init":
        res = init_builder(
            workspace=args.workspace,
            repo_dir=args.repo_dir,
            fw_dir=args.fw_dir,
            esp_dir=args.esp_dir,
            runtime_dir=args.runtime_dir,
            ipsw_url=args.ipsw_url,
            kc_pin=args.pin,
            skip_clone=args.skip_clone,
            skip_kernelcache=args.skip_kernelcache,
        )
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0 if res["ready"] else 1

    if args.cmd == "build":
        try:
            res = build_from_source_tarball(
                source_tarball=args.source_tarball,
                camera_kit=args.camera_kit,
                workspace=args.workspace,
                out_dir=args.out_dir,
                unixnu_commit=args.unixnu_commit,
                release=args.release,
                git_sha=args.git_sha,
                progress=args.progress_ndjson,
            )
        except adrenometal_patches.PatchStateError as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 1
        if args.json or not args.progress_ndjson:
            print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
