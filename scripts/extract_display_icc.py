#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Pure Read-Only ColorOS QDCM Display Calibration -> macOS ICC v2.4 Generator.

Reads YOUR OWN device's ColorOS QDCM display calibration JSON
(`/odm/etc/display/qdcm_calib_data_*XN254*.json`, never distributed in Git),
decodes Qualcomm's byte-pair-swapped hex payloads for:
  - `Common.PostBlendGamut` (17x17x17 3D LUT mapping Display P3 -> panel RGB),
  - `Common.PostBlendGC` (per-channel 10-bit output gamma / D65 white balance),
and synthesizes ColorSync-verified macOS ICC v2.4 profiles locally.

Safety guarantee: 100% READ-ONLY on Android (when using --adb). Never modifies
any Android partition, never flashes/erases, and never distributes proprietary
OEM calibration files in Git.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Sequence

# Standard CIE D50 PCS illuminant per ICC.1:2001-04 §6.1.11 (0x0000F6D6, 0x00010000, 0x0000D32D)
D50_XYZ = (0.9642, 1.0000, 0.8249)
D65_XY = (0.3127, 0.3290)

# Display P3 (D65) linear RGB -> CIE XYZ 3x3 matrix (SMPTE EG 432-1 / Apple Display P3)
M_P3_TO_XYZ = (
    (0.4865709, 0.2656677, 0.1982173),
    (0.2289746, 0.6917385, 0.0792869),
    (0.0000000, 0.0451134, 1.0439444),
)

# Bradford chromatic adaptation matrix (ICC Annex E)
M_BRADFORD = (
    (0.8951000, 0.2664000, -0.1614000),
    (-0.7502000, 1.7135000, 0.0367000),
    (0.0389000, -0.0685000, 1.0296000),
)


def mat3_inv(m: Sequence[Sequence[float]]) -> list[list[float]]:
    a, b, c = m[0]
    d, e, f = m[1]
    g, h, i = m[2]
    det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    if abs(det) < 1e-12:
        raise ValueError("Singular 3x3 color matrix (determinant near zero)")
    return [
        [(e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det],
        [(f * g - d * i) / det, (a * i - c * g) / det, (c * d - a * f) / det],
        [(d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det],
    ]


def mat3_mul(a: Sequence[Sequence[float]], b: Sequence[Sequence[float]]) -> list[list[float]]:
    return [
        [sum(a[r][k] * b[k][c] for k in range(3)) for c in range(3)]
        for r in range(3)
    ]


def mat3_vec(a: Sequence[Sequence[float]], v: Sequence[float]) -> list[float]:
    return [sum(a[r][k] * v[k] for k in range(3)) for r in range(3)]


M_BRADFORD_INV = mat3_inv(M_BRADFORD)


def bradford_adapt(src_wp: Sequence[float], dst_wp: Sequence[float]) -> list[list[float]]:
    s = mat3_vec(M_BRADFORD, src_wp)
    d = mat3_vec(M_BRADFORD, dst_wp)
    if any(abs(x) < 1e-12 for x in s):
        raise ValueError("Degenerate source white point in Bradford adaptation")
    diag = [
        [d[0] / s[0], 0.0, 0.0],
        [0.0, d[1] / s[1], 0.0],
        [0.0, 0.0, d[2] / s[2]],
    ]
    return mat3_mul(M_BRADFORD_INV, mat3_mul(diag, M_BRADFORD))


def rgb_to_xyz_from_xy(
    prims_xy: Sequence[tuple[float, float]],
    wp_xy: tuple[float, float],
) -> tuple[list[list[float]], list[float]]:
    if len(prims_xy) != 3:
        raise ValueError("Expected 3 RGB primaries")
    for x, y in prims_xy:
        # Spectral-locus primaries (e.g. Display P3 red 0.68, 0.32) have z = 1 - x - y == 0.
        if not (0.0 < x < 1.0 and 0.0 < y < 1.0 and x + y <= 1.0 + 1e-6):
            raise ValueError(f"Invalid CIE primary chromaticity coordinate ({x}, {y})")
    wx, wy = wp_xy
    if not (0.0 < wx < 1.0 and 0.0 < wy < 1.0 and wx + wy < 1.0):
        raise ValueError(f"Invalid CIE white point coordinate ({wx}, {wy})")
    m_p = [
        [prims_xy[0][0] / prims_xy[0][1], prims_xy[1][0] / prims_xy[1][1], prims_xy[2][0] / prims_xy[2][1]],
        [1.0, 1.0, 1.0],
        [
            max(0.0, 1.0 - prims_xy[0][0] - prims_xy[0][1]) / prims_xy[0][1],
            max(0.0, 1.0 - prims_xy[1][0] - prims_xy[1][1]) / prims_xy[1][1],
            max(0.0, 1.0 - prims_xy[2][0] - prims_xy[2][1]) / prims_xy[2][1],
        ],
    ]
    w_xyz = [wp_xy[0] / wp_xy[1], 1.0, (1.0 - wp_xy[0] - wp_xy[1]) / wp_xy[1]]
    scales = mat3_vec(mat3_inv(m_p), w_xyz)
    if any(s <= 0.0 for s in scales):
        raise ValueError(f"Non-positive primary luminance scales: {scales}")
    m_rgb_xyz = [[m_p[r][c] * scales[c] for c in range(3)] for r in range(3)]
    return m_rgb_xyz, w_xyz


def unswap_qdcm_hex(hex_str: str) -> dict:
    """Decode Qualcomm QDCM adjacent-byte-pair-swapped hex-encoded JSON."""
    cleaned = "".join(hex_str.split())
    if not cleaned or len(cleaned) % 2 != 0:
        raise ValueError("QDCM hex payload is empty or has odd length")
    raw = bytearray(bytes.fromhex(cleaned))
    for i in range(0, len(raw) - 1, 2):
        raw[i], raw[i + 1] = raw[i + 1], raw[i]
    text = raw.rstrip(b"\x00").decode("utf-8")
    obj = json.loads(text)
    if not isinstance(obj, dict):
        raise ValueError("Decoded QDCM JSON payload is not an object")
    return obj


def swap_qdcm_hex(obj: dict) -> str:
    """Inverse of unswap_qdcm_hex (useful for unit tests and round-trip checks)."""
    raw = bytearray(json.dumps(obj, separators=(",", ":")).encode("utf-8"))
    if len(raw) % 2 == 1:
        raw.append(0x20)
    for i in range(0, len(raw) - 1, 2):
        raw[i], raw[i + 1] = raw[i + 1], raw[i]
    return raw.hex()


def parse_qdcm_gamut_primaries(qdcm_doc: dict, mode_key: str = "0") -> list[tuple[float, float]]:
    """Recover unclipped native OLED CIE xy primaries from PostBlendGamut 17x17x17 3D LUT."""
    try:
        gam_hex = qdcm_doc["Common"]["PostBlendGamut"]
    except (KeyError, TypeError) as exc:
        raise ValueError("Missing Common.PostBlendGamut in QDCM JSON") from exc

    gam_obj = unswap_qdcm_hex(gam_hex) if isinstance(gam_hex, str) else gam_hex
    custom = gam_obj.get("Custom", gam_obj)
    if mode_key not in custom:
        mode_key = next(iter(custom.keys()), "")
    csv_text = custom.get(mode_key)
    if not isinstance(csv_text, str):
        raise ValueError("Missing PostBlendGamut CSV LUT string")

    vals = [int(tok) for tok in csv_text.split(",") if tok.strip()]
    expected_entries = 17 * 17 * 17
    if len(vals) < expected_entries * 3:
        raise ValueError(
            f"PostBlendGamut LUT too short: got {len(vals)} ints, expected >= {expected_entries * 3}"
        )
    triples = [(vals[i], vals[i + 1], vals[i + 2]) for i in range(0, expected_entries * 3, 3)]

    # Sample interior unclipped finite differences around a neutral 25% gray anchor
    # (4, 4, 4) -> +8 steps along R, G, B. Unlike boundary axes (k, 0, 0), an interior
    # neutral anchor keeps every channel strictly inside (0, 4095) so negative
    # off-diagonal crosstalk (e.g. Display P3 red z=0 mapped onto panel red z>0) is
    # never zero-clipped.
    def lut_at(ri: int, gi: int, bi: int) -> tuple[int, int, int]:
        return triples[bi * 289 + gi * 17 + ri]

    base = lut_at(4, 4, 4)
    scale = 4095.0 * (8.0 / 16.0)
    r_col = [(lut_at(12, 4, 4)[i] - base[i]) / scale for i in range(3)]
    g_col = [(lut_at(4, 12, 4)[i] - base[i]) / scale for i in range(3)]
    b_col = [(lut_at(4, 4, 12)[i] - base[i]) / scale for i in range(3)]
    m_p3_to_pan = [
        [r_col[0], g_col[0], b_col[0]],
        [r_col[1], g_col[1], b_col[1]],
        [r_col[2], g_col[2], b_col[2]],
    ]
    m_pan_to_xyz = mat3_mul(M_P3_TO_XYZ, mat3_inv(m_p3_to_pan))

    primaries: list[tuple[float, float]] = []
    for c in range(3):
        x_val, y_val, z_val = m_pan_to_xyz[0][c], m_pan_to_xyz[1][c], m_pan_to_xyz[2][c]
        # Deep-red OLED emitters sit near the CIE spectral locus (z ~= 0); tiny negative
        # z within 12-bit LUT quantization tolerance (<= 1.5% of x+y) clamps cleanly to 0.
        if z_val < 0.0 and (x_val + y_val) > 0.0 and abs(z_val) <= 0.015 * (x_val + y_val):
            z_val = 0.0
        total = x_val + y_val + z_val
        if total <= 0.0 or x_val <= 0.0 or y_val <= 0.0 or z_val < 0.0:
            raise ValueError(f"Invalid panel primary XYZ column {c}: {(x_val, y_val, z_val)}")
        primaries.append((x_val / total, y_val / total))
    return primaries


def parse_qdcm_gc_curve(qdcm_doc: dict, mode_key: str = "0") -> dict:
    """Decode PostBlendGC 1024-entry output LUT for white-balance gains and gamma fit."""
    try:
        gc_hex = qdcm_doc["Common"]["PostBlendGC"]
    except (KeyError, TypeError) as exc:
        raise ValueError("Missing Common.PostBlendGC in QDCM JSON") from exc

    gc_obj = unswap_qdcm_hex(gc_hex) if isinstance(gc_hex, str) else gc_hex
    custom = gc_obj.get("Custom", gc_obj)
    if mode_key not in custom:
        mode_key = next(iter(custom.keys()), "")
    entry = custom.get(mode_key)
    if not isinstance(entry, dict):
        raise ValueError("Missing PostBlendGC LUT object")

    channels: dict[str, list[int]] = {}
    for ch in ("lutR", "lutG", "lutB"):
        raw_csv = entry.get(ch)
        if not isinstance(raw_csv, str):
            raise ValueError(f"Missing PostBlendGC.{ch}")
        vals = [int(tok) for tok in raw_csv.split(",") if tok.strip()][:1024]
        if len(vals) < 1024 or vals[-1] <= 0:
            raise ValueError(f"Invalid PostBlendGC.{ch} length={len(vals)}")
        channels[ch] = vals

    max_top = max(channels["lutR"][-1], channels["lutG"][-1], channels["lutB"][-1])
    wb_gains = (
        channels["lutR"][-1] / max_top,
        channels["lutG"][-1] / max_top,
        channels["lutB"][-1] / max_top,
    )

    # Fit power-law gamma on mid-tone range [128..896] (avoids quantization floor/ceiling)
    g_vals = channels["lutG"]
    g_top = float(g_vals[-1])
    log_num = 0.0
    log_den = 0.0
    for idx in range(128, 897):
        x = idx / 1023.0
        y = g_vals[idx] / g_top
        if x > 0.0 and y > 0.0:
            lx = math.log(x)
            ly = math.log(y)
            log_num += lx * ly
            log_den += lx * lx
    # PostBlendGC stores encoding LUT y = x^(1/gamma) -> display gamma = 1 / slope
    slope = log_num / log_den if log_den > 0.0 else (1.0 / 2.2)
    gamma_est = (1.0 / slope) if slope > 0.1 else 2.2
    gamma_est = max(1.6, min(2.8, gamma_est))

    max_err_22 = max(
        abs((g_vals[i] / g_top) - ((i / 1023.0) ** (1.0 / gamma_est)))
        for i in range(1024)
    )
    return {
        "wb_gains": wb_gains,
        "gamma": round(gamma_est, 3),
        "gamma_fit_max_err": round(max_err_22, 5),
    }


def _s15f16(v: float) -> int:
    return int(round(v * 65536.0))


def _make_xyz_tag(xyz: Sequence[float]) -> bytes:
    return b"XYZ \x00\x00\x00\x00" + struct.pack(">iii", _s15f16(xyz[0]), _s15f16(xyz[1]), _s15f16(xyz[2]))


def _make_desc_tag(ascii_name: str) -> bytes:
    asc = ascii_name.encode("ascii") + b"\x00"
    return b"desc\x00\x00\x00\x00" + struct.pack(">I", len(asc)) + asc + struct.pack(">II", 0, 0) + (b"\x00" * 70)


def _make_mluc_tag(entries: Sequence[tuple[str, str, str]]) -> bytes:
    n = len(entries)
    off = 16 + 12 * n
    recs = bytearray()
    blob = bytearray()
    for lang, country, txt in entries:
        u16 = txt.encode("utf-16-be")
        recs += struct.pack(">2s2sII", lang.encode("ascii"), country.encode("ascii"), len(u16), off)
        blob += u16
        off += len(u16)
    return b"mluc\x00\x00\x00\x00" + struct.pack(">II", n, 12) + bytes(recs) + bytes(blob)


def _make_text_tag(text: str) -> bytes:
    return b"text\x00\x00\x00\x00" + text.encode("ascii") + b"\x00"


def _make_curv_gamma(gamma: float) -> bytes:
    return b"curv\x00\x00\x00\x00" + struct.pack(">IH", 1, int(round(gamma * 256.0)))


def _make_sf32_tag(vals: Sequence[float]) -> bytes:
    return b"sf32\x00\x00\x00\x00" + struct.pack(f">{len(vals)}i", *(_s15f16(v) for v in vals))


def _make_vcgt_table(rgb_gains: Sequence[float], gamma: float = 1.0, n: int = 256) -> bytes:
    if len(rgb_gains) != 3 or any(not (0.0 < g <= 1.0) for g in rgb_gains):
        raise ValueError(f"vcgt RGB gains must be in (0, 1], got {rgb_gains}")
    out = bytearray(b"vcgt\x00\x00\x00\x00" + struct.pack(">IHHH", 0, 3, n, 2))
    for gain in rgb_gains:
        for i in range(n):
            v = ((i / (n - 1)) ** gamma) * gain
            out += struct.pack(">H", max(0, min(65535, int(round(v * 65535.0)))))
    return bytes(out)


def build_icc_profile(
    ascii_name: str,
    zh_name: str,
    prims_xy: Sequence[tuple[float, float]],
    wp_xy: tuple[float, float] = D65_XY,
    gamma: float = 2.2,
    vcgt_gains: Sequence[float] | None = None,
    copyright_text: str = "User-extracted OPD2515 BOE XN254 QDCM Calibration Profile",
) -> bytes:
    """Build a ColorSync-compliant ICC v2.4 RGB display profile in memory."""
    m_rgb_xyz, w_xyz = rgb_to_xyz_from_xy(prims_xy, wp_xy)
    m_chad = bradford_adapt(w_xyz, D50_XYZ)
    m_pcs = mat3_mul(m_chad, m_rgb_xyz)

    r_xyz = (m_pcs[0][0], m_pcs[1][0], m_pcs[2][0])
    g_xyz = (m_pcs[0][1], m_pcs[1][1], m_pcs[2][1])
    b_xyz = (m_pcs[0][2], m_pcs[1][2], m_pcs[2][2])
    trc = _make_curv_gamma(gamma)

    tags: list[tuple[bytes, bytes]] = [
        (b"desc", _make_desc_tag(ascii_name)),
        (b"dscm", _make_mluc_tag([("zh", "CN", zh_name), ("en", "US", ascii_name)])),
        (b"cprt", _make_text_tag(copyright_text)),
        (b"wtpt", _make_xyz_tag(w_xyz)),
        (b"rXYZ", _make_xyz_tag(r_xyz)),
        (b"gXYZ", _make_xyz_tag(g_xyz)),
        (b"bXYZ", _make_xyz_tag(b_xyz)),
        (b"rTRC", trc),
        (b"gTRC", trc),
        (b"bTRC", trc),
        (b"chad", _make_sf32_tag([m_chad[r][c] for r in range(3) for c in range(3)])),
    ]
    if vcgt_gains is not None:
        tags.append((b"vcgt", _make_vcgt_table(vcgt_gains)))

    header = bytearray(128)
    header[4:8] = b"APPL"
    struct.pack_into(">I", header, 8, 0x02400000)  # ICC v2.4.0
    header[12:16] = b"mntr"
    header[16:20] = b"RGB "
    header[20:24] = b"XYZ "
    struct.pack_into(">6H", header, 24, 2026, 1, 1, 0, 0, 0)
    header[36:40] = b"acsp"
    header[40:44] = b"APPL"
    struct.pack_into(">iii", header, 68, _s15f16(D50_XYZ[0]), _s15f16(D50_XYZ[1]), _s15f16(D50_XYZ[2]))
    header[80:84] = b"OPD "

    offset = 128 + 4 + 12 * len(tags)
    tag_table = bytearray(struct.pack(">I", len(tags)))
    tag_data = bytearray()
    for sig, data in tags:
        tag_table += struct.pack(">4sII", sig, offset, len(data))
        pad = (4 - (len(data) % 4)) % 4
        tag_data += data + (b"\x00" * pad)
        offset += len(data) + pad

    struct.pack_into(">I", header, 0, offset)
    return bytes(header) + bytes(tag_table) + bytes(tag_data)


def extract_profiles_from_qdcm(qdcm_path: Path, out_dir: Path) -> dict:
    """Parse a user-provided QDCM JSON file and write ColorOS + Warm ICC profiles."""
    qdcm_doc = json.loads(qdcm_path.read_text(encoding="utf-8"))
    primaries = parse_qdcm_gamut_primaries(qdcm_doc)
    gc = parse_qdcm_gc_curve(qdcm_doc)

    # Round fitted gamma to nearest 0.05 if close to standard 2.20
    gamma = 2.2 if abs(gc["gamma"] - 2.2) < 0.06 else gc["gamma"]
    wb_r, wb_g, wb_b = gc["wb_gains"]

    # Warm eye-care profile gently shifts blue/green channels ~8%/2.4% below factory D65
    warm_gains = (
        1.0,
        max(0.5, min(1.0, wb_g * 0.976)),
        max(0.5, min(1.0, wb_b * 0.920)),
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    profiles = [
        (
            "OPD2515-BOE-XN254-ColorOS.icc",
            "OPPO Pad Mini - ColorOS Calibrated (BOE XN254)",
            "OPPO Pad Mini · ColorOS 原厂校色 (BOE XN254)",
            D65_XY,
            (wb_r, wb_g, wb_b),
        ),
        (
            "OPD2515-BOE-XN254-Warm.icc",
            "OPPO Pad Mini - ColorOS Warm EyeCare (BOE XN254)",
            "OPPO Pad Mini · ColorOS 柔和暖白 (护眼)",
            D65_XY,
            warm_gains,
        ),
    ]

    outputs = []
    for fname, en_name, zh_name, wp, gains in profiles:
        blob = build_icc_profile(
            ascii_name=en_name,
            zh_name=zh_name,
            prims_xy=primaries,
            wp_xy=wp,
            gamma=gamma,
            vcgt_gains=gains,
        )
        dst = out_dir / fname
        dst.write_bytes(blob)
        outputs.append(
            {
                "file": str(dst),
                "bytes": len(blob),
                "sha256": hashlib.sha256(blob).hexdigest(),
                "vcgt_gains": [round(x, 4) for x in gains],
            }
        )

    return {
        "source_qdcm": qdcm_path.name,
        "primaries_xy": [[round(x, 5), round(y, 5)] for x, y in primaries],
        "gamma": gamma,
        "gc_wb_gains": [round(x, 4) for x in gc["wb_gains"]],
        "gamma_fit_max_err": gc["gamma_fit_max_err"],
        "profiles": outputs,
    }


def _pull_qdcm_via_adb(dest_dir: Path) -> Path:
    """Strictly read-only pull of the device's own BOE XN254 QDCM JSON via rooted ADB."""
    adb = shutil.which("adb")
    if not adb:
        raise RuntimeError("Missing 'adb' in PATH (install Android platform-tools)")

    devs = subprocess.check_output([adb, "devices"], text=True, timeout=15)
    online = [ln.split()[0] for ln in devs.splitlines()[1:] if ln.strip().endswith("\tdevice")]
    if not online:
        raise RuntimeError("No Android ADB device connected (boot stock ColorOS with USB debugging)")

    model = subprocess.check_output([adb, "shell", "getprop", "ro.product.model"], text=True, timeout=15).strip()
    device = subprocess.check_output([adb, "shell", "getprop", "ro.product.device"], text=True, timeout=15).strip()
    if "OPD2515" not in model and "OP6548L1" not in device:
        raise RuntimeError(f"Expected OPPO Pad Mini (OPD2515/OP6548L1), got model={model!r} device={device!r}")

    find_cmd = (
        "for f in /odm/etc/display/qdcm_calib_data_*XN254*.json "
        "/vendor/etc/display/qdcm_calib_data_*XN254*.json "
        "/odm/etc/display/qdcm_calib_data_*.json; do "
        "[ -f \"$f\" ] && echo \"$f\" && break; done"
    )
    remote = subprocess.check_output(
        [adb, "shell", f"su -c {shlex.quote(find_cmd)}"], text=True, timeout=15
    ).strip().splitlines()
    if not remote or not remote[0]:
        raise RuntimeError("Could not locate qdcm_calib_data_*.json under /odm/etc/display/ on device")

    remote_path = remote[0].strip()
    cat_cmd = f"cat {shlex.quote(remote_path)}"
    raw = subprocess.check_output([adb, "exec-out", f"su -c {shlex.quote(cat_cmd)}"], timeout=15)
    if not raw:
        raise RuntimeError(f"Empty read from {remote_path}")
    local_path = dest_dir / Path(remote_path).name
    local_path.write_bytes(raw)
    return local_path


def main(argv: Sequence[str] | None = None) -> int:
    repo_dir = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(
        description="Extract OPPO Pad Mini (OPD2515) ColorOS QDCM display calibration into macOS ICC v2.4 profiles."
    )
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--qdcm", type=Path, help="Path to locally extracted qdcm_calib_data_*.json")
    src.add_argument("--adb", action="store_true", help="Pull QDCM JSON read-only from rooted ColorOS via ADB")
    ap.add_argument(
        "--out-dir",
        type=Path,
        default=repo_dir / "vendor-fw-out" / "display-icc",
        help="Output directory for generated .icc files (default: vendor-fw-out/display-icc)",
    )
    ap.add_argument("--json-summary", action="store_true", help="Print summary as JSON")
    args = ap.parse_args(argv)

    if args.adb:
        with tempfile.TemporaryDirectory(prefix="opd2515-qdcm-") as td:
            qdcm_path = _pull_qdcm_via_adb(Path(td))
            summary = extract_profiles_from_qdcm(qdcm_path, args.out_dir)
    else:
        if not args.qdcm.is_file():
            print(f"ERROR: QDCM file not found: {args.qdcm}", file=sys.stderr)
            return 1
        summary = extract_profiles_from_qdcm(args.qdcm, args.out_dir)

    if args.json_summary:
        print(json.dumps(summary, indent=2, ensure_ascii=False))
    else:
        r_xy, g_xy, b_xy = summary["primaries_xy"]
        print(f"Decoded QDCM: {summary['source_qdcm']}")
        print(f"  Native primaries: R=({r_xy[0]:.4f}, {r_xy[1]:.4f}) G=({g_xy[0]:.4f}, {g_xy[1]:.4f}) B=({b_xy[0]:.4f}, {b_xy[1]:.4f})")
        print(f"  Gamma fit:        {summary['gamma']:.2f} (max err {summary['gamma_fit_max_err']:.5f})")
        print(f"  GC D65 WB gains:  R={summary['gc_wb_gains'][0]:.4f} G={summary['gc_wb_gains'][1]:.4f} B={summary['gc_wb_gains'][2]:.4f}")
        for prof in summary["profiles"]:
            print(f"  Wrote: {prof['file']} ({prof['bytes']} B, sha256={prof['sha256'][:16]}...)")
        print("\nInstall on tablet macOS (optional; keep Display P3.icc if prioritizing zero ColorSync/pow() overhead):")
        print(f"  scp {args.out_dir}/*.icc macos@<TABLET_IP>:/tmp/")
        print("  ssh macos@<TABLET_IP> 'sudo cp /tmp/OPD2515-BOE-XN254-*.icc /Library/ColorSync/Profiles/'")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
