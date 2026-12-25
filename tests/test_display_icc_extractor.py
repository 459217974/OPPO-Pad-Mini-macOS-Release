#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Gate C host unit tests for ColorOS QDCM -> macOS ICC v2.4 display calibration extractor.

All test fixtures are synthesized from independent CIE colorimetric ground truth
(ITU-R BT.709 / SMPTE Display P3 / ICC v2.4 spec) — zero proprietary OEM data.
"""

from __future__ import annotations

import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import extract_display_icc as icc  # noqa: E402


def _build_synthetic_qdcm(
    panel_prims_xy: list[tuple[float, float]],
    wb_gains: tuple[float, float, float],
    gamma: float = 2.2,
) -> dict:
    """Forward-synthesize a valid 17x17x17 PostBlendGamut + 1280-entry PostBlendGC QDCM JSON."""
    m_pan_xyz, _ = icc.rgb_to_xyz_from_xy(panel_prims_xy, icc.D65_XY)
    m_p3_to_pan = icc.mat3_mul(icc.mat3_inv(m_pan_xyz), icc.M_P3_TO_XYZ)

    # 17x17x17 3D LUT ordered as (b, g, r) -> index = b*289 + g*17 + r
    lut_vals: list[str] = []
    for bi in range(17):
        for gi in range(17):
            for ri in range(17):
                p3_vec = (ri / 16.0, gi / 16.0, bi / 16.0)
                pan_vec = icc.mat3_vec(m_p3_to_pan, p3_vec)
                for c in pan_vec:
                    q = max(0, min(4095, int(round(c * 4095.0))))
                    lut_vals.append(str(q))

    gc_entry = {}
    for ch, gain in zip(("lutR", "lutG", "lutB"), wb_gains):
        pts = [str(int(round(((i / 1023.0) ** (1.0 / gamma)) * 1023.0 * gain))) for i in range(1024)]
        # Qualcomm PostBlendGC stores 1280 entries (1024 active + 256 tail)
        pts.extend(["1023"] * 256)
        gc_entry[ch] = ",".join(pts)

    return {
        "Common": {
            "PostBlendGamut": icc.swap_qdcm_hex({"Custom": {"0": ",".join(lut_vals)}}),
            "PostBlendGC": icc.swap_qdcm_hex({"Custom": {"0": gc_entry}}),
        }
    }


def _parse_icc_tags(blob: bytes) -> dict[bytes, bytes]:
    count = struct.unpack_from(">I", blob, 128)[0]
    tags: dict[bytes, bytes] = {}
    for idx in range(count):
        sig, off, sz = struct.unpack_from(">4sII", blob, 132 + idx * 12)
        tags[sig] = blob[off : off + sz]
    return tags


def _read_xyz_tag(tag_bytes: bytes) -> tuple[float, float, float]:
    assert tag_bytes[:4] == b"XYZ "
    x, y, z = struct.unpack_from(">iii", tag_bytes, 8)
    return (x / 65536.0, y / 65536.0, z / 65536.0)


class DisplayIccExtractorTests(unittest.TestCase):
    def test_qdcm_hex_swap_roundtrip_and_rejects_malformed(self):
        sample = {"Custom": {"0": "1,2,3"}}
        encoded = icc.swap_qdcm_hex(sample)
        self.assertEqual(icc.unswap_qdcm_hex(encoded), sample)

        with self.assertRaises(ValueError):
            icc.unswap_qdcm_hex("")
        with self.assertRaises(ValueError):
            icc.unswap_qdcm_hex("abc")  # odd length

    def test_synthetic_wide_gamut_primaries_and_gc_recovery(self):
        # Independent synthetic wide-gamut OLED primaries (strictly wider than Display P3)
        expected_prims = [(0.6900, 0.3080), (0.2450, 0.7150), (0.1420, 0.0520)]
        expected_wb = (1.0000, 0.9680, 0.9410)
        qdcm = _build_synthetic_qdcm(expected_prims, expected_wb, gamma=2.2)

        got_prims = icc.parse_qdcm_gamut_primaries(qdcm)
        for (ex, ey), (gx, gy) in zip(expected_prims, got_prims):
            self.assertAlmostEqual(gx, ex, places=3)
            self.assertAlmostEqual(gy, ey, places=3)

        got_gc = icc.parse_qdcm_gc_curve(qdcm)
        for eg, gg in zip(expected_wb, got_gc["wb_gains"]):
            self.assertAlmostEqual(gg, eg, places=2)
        self.assertAlmostEqual(got_gc["gamma"], 2.2, delta=0.05)

    def test_icc_v24_structure_d50_sum_and_colorsync_verify(self):
        # Use standard Display P3 primaries as independent authority vector
        p3_prims = [(0.6800, 0.3200), (0.2650, 0.6900), (0.1500, 0.0600)]
        blob = icc.build_icc_profile(
            ascii_name="Synthetic Test Display (P3)",
            zh_name="合成测试色彩配置文件",
            prims_xy=p3_prims,
            wp_xy=icc.D65_XY,
            gamma=2.2,
            vcgt_gains=(1.0, 0.98, 0.95),
        )

        # Header validation per ICC.1:2001-04 (v2.4.0) including exact PCS D50 illuminant §6.1.11
        declared_size = struct.unpack_from(">I", blob, 0)[0]
        self.assertEqual(declared_size, len(blob))
        self.assertEqual(blob[12:24], b"mntrRGB XYZ ")
        self.assertEqual(blob[36:40], b"acsp")
        self.assertEqual(blob[68:80], struct.pack(">iii", 0x0000F6D6, 0x00010000, 0x0000D32D))

        tags = _parse_icc_tags(blob)
        for req in (b"desc", b"dscm", b"cprt", b"wtpt", b"rXYZ", b"gXYZ", b"bXYZ", b"rTRC", b"gTRC", b"bTRC", b"chad", b"vcgt"):
            self.assertIn(req, tags, f"Missing required ICC tag {req!r}")

        # Fundamental ICC invariant: adapted primaries rXYZ + gXYZ + bXYZ == D50 PCS white
        r_xyz = _read_xyz_tag(tags[b"rXYZ"])
        g_xyz = _read_xyz_tag(tags[b"gXYZ"])
        b_xyz = _read_xyz_tag(tags[b"bXYZ"])
        for i in range(3):
            self.assertAlmostEqual(r_xyz[i] + g_xyz[i] + b_xyz[i], icc.D50_XYZ[i], places=3)

        # Verify vcgt endpoints reflect requested gains
        vcgt = tags[b"vcgt"]
        self.assertEqual(vcgt[:4], b"vcgt")
        ch_count, entry_count, entry_sz = struct.unpack_from(">HHH", vcgt, 12)
        self.assertEqual((ch_count, entry_count, entry_sz), (3, 256, 2))
        r_max = struct.unpack_from(">H", vcgt, 18 + (255 * 2))[0] / 65535.0
        g_max = struct.unpack_from(">H", vcgt, 18 + (256 + 255) * 2)[0] / 65535.0
        b_max = struct.unpack_from(">H", vcgt, 18 + (512 + 255) * 2)[0] / 65535.0
        self.assertAlmostEqual(r_max, 1.0, places=3)
        self.assertAlmostEqual(g_max, 0.98, places=3)
        self.assertAlmostEqual(b_max, 0.95, places=3)

        # On macOS runners (Gate C), validate with native ColorSync via CoreGraphics/sips
        if sys.platform == "darwin":
            with tempfile.TemporaryDirectory() as td:
                p = Path(td) / "synthetic.icc"
                p.write_bytes(blob)
                r = subprocess.run(
                    ["sips", "-g", "description", str(p)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(r.returncode, 0, f"sips rejected generated ICC: {r.stderr}")

    def test_end_to_end_cli_on_synthetic_qdcm_file(self):
        prims = [(0.6840, 0.3150), (0.2580, 0.7060), (0.1380, 0.0500)]
        qdcm = _build_synthetic_qdcm(prims, (1.0, 0.978, 0.972), gamma=2.2)
        with tempfile.TemporaryDirectory() as td:
            qdcm_path = Path(td) / "qdcm_calib_data_synthetic.json"
            out_dir = Path(td) / "out_icc"
            qdcm_path.write_text(json.dumps(qdcm), encoding="utf-8")

            rc = icc.main(["--qdcm", str(qdcm_path), "--out-dir", str(out_dir), "--json-summary"])
            self.assertEqual(rc, 0)
            cal_icc = out_dir / "OPD2515-BOE-XN254-ColorOS.icc"
            warm_icc = out_dir / "OPD2515-BOE-XN254-Warm.icc"
            self.assertTrue(cal_icc.is_file())
            self.assertTrue(warm_icc.is_file())

            # Warm.icc wtpt must never be cooler (lower x / higher CCT) than D65
            warm_tags = _parse_icc_tags(warm_icc.read_bytes())
            wx, wy, wz = _read_xyz_tag(warm_tags[b"wtpt"])
            w_sum = wx + wy + wz
            warm_x = wx / w_sum
            self.assertGreaterEqual(warm_x, icc.D65_XY[0] - 1e-4)

    def test_invalid_inputs_fail_closed(self):
        with self.assertRaises(ValueError):
            icc.parse_qdcm_gamut_primaries({"Common": {}})
        with self.assertRaises(ValueError):
            icc.rgb_to_xyz_from_xy([(0.5, 0.5), (0.5, 0.5), (0.5, 0.5)], icc.D65_XY)
        with self.assertRaises(ValueError):
            icc.build_icc_profile("Bad", "Bad", [(0.68, 0.32), (0.265, 0.69), (0.15, 0.06)], vcgt_gains=(1.2, 1.0, 1.0))
        with self.assertRaises(ValueError):
            icc.rgb_to_xyz_from_xy([(0.72, 0.35), (0.265, 0.69), (0.15, 0.06)], icc.D65_XY)

    def test_spectral_locus_red_quantization_boundary(self):
        # Spectral-locus red (z == 0, x + y == 1.0) is common on wide-gamut OLED panels
        # and can overshoot by ~0.001 under 12-bit LUT quantization.
        prims = [(0.6840, 0.3160), (0.2580, 0.7070), (0.1370, 0.0490)]
        qdcm = _build_synthetic_qdcm(prims, (1.0, 0.9785, 0.9726), gamma=2.2)
        got = icc.parse_qdcm_gamut_primaries(qdcm)
        blob = icc.build_icc_profile("Spectral Locus OLED", "光谱边界测试", got, icc.D65_XY, 2.2, (1.0, 0.9785, 0.9726))
        self.assertGreater(len(blob), 512)
        self.assertLessEqual(got[0][0] + got[0][1], 1.0 + 1e-6)


    def test_pull_qdcm_via_adb_quotes_shell_command_for_adb_shell(self):
        """Regression: adb shell joins argv with spaces before passing to /system/bin/sh -c,
        so passing ['adb', 'shell', 'su', '-c', 'for ...; do ...; done'] breaks at ';'."""
        seen_cmds: list[list[str]] = []

        def fake_check_output(cmd, *args, **kwargs):
            seen_cmds.append(list(cmd))
            if cmd[1] == "devices":
                return "List of devices attached\ncc2cd7f9\tdevice\n"
            if cmd[1:3] == ["shell", "getprop"] and cmd[3] == "ro.product.model":
                return "OPD2515\n"
            if cmd[1:3] == ["shell", "getprop"] and cmd[3] == "ro.product.device":
                return "OP6548L1\n"
            if cmd[1] == "shell":
                # Simulate Android adbd joining cmd[2:] with spaces and executing via sh -c
                joined = " ".join(cmd[2:])
                self.assertTrue(
                    joined.startswith("su -c '") and joined.endswith("'"),
                    f"adb shell su -c payload must be single-quoted to survive sh -c: {joined!r}",
                )
                return "/odm/etc/display/qdcm_calib_data_XN254_P_D_2_A0040_dsc_cmd_mode_panel.json\n"
            if cmd[1] == "exec-out":
                joined = " ".join(cmd[2:])
                self.assertTrue(
                    joined.startswith("su -c '") and joined.endswith("'"),
                    f"adb exec-out su -c payload must be single-quoted: {joined!r}",
                )
                return b'{"Common":{}}'
            raise AssertionError(f"Unexpected adb invocation: {cmd}")

        with tempfile.TemporaryDirectory() as td:
            with patch.object(icc.shutil, "which", return_value="/usr/bin/adb"), patch.object(
                icc.subprocess, "check_output", side_effect=fake_check_output
            ):
                local_path = icc._pull_qdcm_via_adb(Path(td))
            self.assertEqual(local_path.name, "qdcm_calib_data_XN254_P_D_2_A0040_dsc_cmd_mode_panel.json")
            self.assertEqual(local_path.read_bytes(), b'{"Common":{}}')


if __name__ == "__main__":
    unittest.main()
