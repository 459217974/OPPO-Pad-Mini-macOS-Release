#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Render the UniXNU boot picker to PNG on the Mac, without UEFI.

Takes PickerDraw.c, PickerDraw.h, PickerFont.h and PickerModel.h out of
board/opd2515/unixnu-patches/0002-boot-picker.patch, builds
tools/boot-picker/render_preview.c against them and writes one PNG per frame
(portrait 1680x2520 and landscape 2520x1680: countdown, each selection, a
notice) into the output directory. With a face mark file (made by
make_private_mark.py) its mask is engraved into Macintosh HD as on a device
that holds it. PNG conversion needs Pillow; without it the PPM files are left
as they are.

Usage:
  python3 tools/boot-picker/render_preview.py [out dir [face mark file]]
  (default out dir: out/boot-picker-preview)
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / "board" / "opd2515" / "unixnu-patches" / "0002-boot-picker.patch"
RENDERER = ROOT / "tools" / "boot-picker" / "render_preview.c"
LIB = "package/UniXNUPkg/Library/UniXNULib"
FILES = ("PickerDraw.c", "PickerDraw.h", "PickerFont.h", "PickerModel.h")


def extract(dest: Path) -> Path:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env["GIT_CEILING_DIRECTORIES"] = str(dest.parent)
    args = ["git", "apply", *(f"--include={LIB}/{name}" for name in FILES), str(PATCH)]
    subprocess.run(args, cwd=dest, env=env, check=True, timeout=60)
    return dest / LIB


def main() -> int:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "out" / "boot-picker-preview"
    out.mkdir(parents=True, exist_ok=True)
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        print("no C compiler", file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        tmp_dir = Path(tmp)
        inc = extract(tmp_dir)
        exe = tmp_dir / "render_preview"
        subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(inc),
                        str(RENDERER), "-o", str(exe)], check=True, timeout=300)
        mark = [str(Path(sys.argv[2]).resolve())] if len(sys.argv) > 2 else []
        subprocess.run([str(exe), str(out), *mark], check=True, timeout=300)
    try:
        from PIL import Image
    except ImportError:
        print(f"PPM frames in {out} (install Pillow for PNG)")
        return 0
    for ppm in sorted(out.glob("*.ppm")):
        Image.open(ppm).save(ppm.with_suffix(".png"))
        ppm.unlink()
        print(ppm.with_suffix(".png"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
