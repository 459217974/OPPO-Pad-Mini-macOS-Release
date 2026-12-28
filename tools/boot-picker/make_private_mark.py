#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Make the boot picker's face mark file from artwork you supply.

The boot picker engraves the mask in \\EFI\\UniXNU\\Picker\\private\\macos-mark.bin
into the face of the Macintosh HD disk when that file exists on the volume it
was started from, and leaves the face plain otherwise. This script turns a
glyph of a font, a PNG or an SVG on your own machine into that file. It holds
no artwork itself.

The output is for your own device. Keep it out of the repository and do not
distribute it: it carries whatever the artwork you gave it carries, including
trademarks.

  make_private_mark.py --font FONT --char U+XXXX --out macos-mark.bin
  make_private_mark.py --image mark.png --out macos-mark.bin
  make_private_mark.py --svg mark.svg --out macos-mark.bin      (needs cairosvg)
  make_private_mark.py --check macos-mark.bin

A PNG with an alpha channel gives its alpha; one without gives dark ink on a
light background (coverage = 255 - luminance). The ink is cropped, scaled to
--height pixels (default 192) and padded by two clear pixels on each side.

File format (little-endian), as PickerDraw.h describes and pk_mark_parse checks:

  offset  size   field
  0       4      magic "PKMK"
  4       1      version, 1
  5       1      kind, 1: 8-bit coverage mask
  6       2      width, 8 to 256
  8       2      height, 8 to 256
  10      2      reserved, 0
  12      4      FNV-1a 32 of the mask bytes
  16      w * h  mask, rows from the top, 0 clear to 255 full

The file is exactly 16 + width * height bytes, at most 65552 (256 x 256).
Needs Pillow.
"""
import argparse
import io
import pathlib
import struct
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFont

MAGIC = b"PKMK"
HEADER = 16
MIN_DIM = 8
MAX_DIM = 256
MAX_FILE = HEADER + MAX_DIM * MAX_DIM
PAD = 2


def fnv1a32(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h


def parse(blob: bytes) -> tuple[int, int, bytes]:
    """Same checks as pk_mark_parse. Raises ValueError."""
    if not HEADER <= len(blob) <= MAX_FILE:
        raise ValueError(f"size {len(blob)} outside {HEADER}..{MAX_FILE}")
    magic, version, kind, w, h, reserved, digest = struct.unpack_from("<4sBBHHHI", blob)
    if magic != MAGIC or version != 1 or kind != 1 or reserved != 0:
        raise ValueError("bad header")
    if not (MIN_DIM <= w <= MAX_DIM and MIN_DIM <= h <= MAX_DIM):
        raise ValueError(f"dimensions {w}x{h} outside {MIN_DIM}..{MAX_DIM}")
    if len(blob) != HEADER + w * h:
        raise ValueError(f"size {len(blob)} is not {HEADER} + {w}x{h}")
    mask = blob[HEADER:]
    if fnv1a32(mask) != digest:
        raise ValueError("checksum mismatch")
    return w, h, mask


def from_font(path: str, char: str) -> Image.Image:
    cp = int(char[2:] if char.upper().startswith("U+") else char, 16)
    font = ImageFont.truetype(path, 1024)
    text = chr(cp)
    missing = font.getmask(chr(0x10FFFD))
    if bytes(font.getmask(text)) == bytes(missing) and font.getmask(text).size == missing.size:
        raise SystemExit(f"{path} has no glyph for U+{cp:04X}")
    x0, y0, x1, y1 = font.getbbox(text)
    im = Image.new("L", (x1 - x0 + 8, y1 - y0 + 8), 0)
    ImageDraw.Draw(im).text((4 - x0, 4 - y0), text, fill=255, font=font)
    return im


def from_image(im: Image.Image) -> Image.Image:
    if im.mode in ("RGBA", "LA") or (im.mode == "P" and "transparency" in im.info):
        alpha = im.convert("RGBA").getchannel("A")
        if alpha.getextrema() != (255, 255):
            return alpha
    return ImageChops.invert(im.convert("L"))


def from_svg(path: str) -> Image.Image:
    try:
        import cairosvg
    except ImportError:
        raise SystemExit("--svg needs cairosvg (pip install cairosvg), or convert the SVG to PNG and use --image")
    png = cairosvg.svg2png(url=path, output_height=1024)
    return from_image(Image.open(io.BytesIO(png)))


def build(src: Image.Image, height: int) -> bytes:
    box = src.getbbox()
    if box is None:
        raise SystemExit("the artwork has no ink")
    ink = src.crop(box)
    h = height
    w = max(1, round(ink.width * h / ink.height))
    if w > MAX_DIM - 2 * PAD:
        w = MAX_DIM - 2 * PAD
        h = max(1, round(ink.height * w / ink.width))
    ink = ink.resize((w, h), Image.LANCZOS)
    mask = Image.new("L", (w + 2 * PAD, h + 2 * PAD), 0)
    mask.paste(ink, (PAD, PAD))
    data = mask.tobytes()
    blob = struct.pack("<4sBBHHHI", MAGIC, 1, 1, mask.width, mask.height, 0, fnv1a32(data)) + data
    parse(blob)
    return blob


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--font", help="font file holding the glyph")
    src.add_argument("--image", help="PNG with the mark")
    src.add_argument("--svg", help="SVG with the mark")
    src.add_argument("--check", type=pathlib.Path, help="check an existing file and print its size")
    ap.add_argument("--char", help="code point of the glyph, U+XXXX (with --font)")
    ap.add_argument("--height", type=int, default=192, help=f"mark height in pixels, {MIN_DIM}..{MAX_DIM - 2 * PAD}")
    ap.add_argument("--out", type=pathlib.Path)
    ap.add_argument("--preview", type=pathlib.Path, help="also write the mask as a PNG")
    args = ap.parse_args()

    if args.check:
        try:
            w, h, _ = parse(args.check.read_bytes())
        except ValueError as e:
            print(f"{args.check}: rejected: {e}", file=sys.stderr)
            return 1
        print(f"{args.check}: {w}x{h} mask, {HEADER + w * h} bytes")
        return 0

    if args.out is None:
        ap.error("--out is required")
    if not MIN_DIM <= args.height <= MAX_DIM - 2 * PAD:
        ap.error(f"--height must be {MIN_DIM}..{MAX_DIM - 2 * PAD}")
    if args.font:
        if not args.char:
            ap.error("--font needs --char")
        art = from_font(args.font, args.char)
    elif args.image:
        art = from_image(Image.open(args.image))
    else:
        art = from_svg(args.svg)

    blob = build(art, args.height)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(blob)
    w, h, mask = parse(blob)
    if args.preview:
        Image.frombytes("L", (w, h), mask).save(args.preview)
    print(f"{args.out}: {w}x{h} mask, {len(blob)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
