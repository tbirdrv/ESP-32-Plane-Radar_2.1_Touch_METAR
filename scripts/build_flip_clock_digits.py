#!/usr/bin/env python3
"""Rasterize the flip-clock digits from the licensed Noto Sans font."""

import argparse
import hashlib
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FONT_SHA256 = "c976e4b1b99edc88775377fcc21692ca4bfa46b6d6ca6522bfda505b28ff9d6a"
WIDTH = 76
HEIGHT = 200
OUTPUT = Path(__file__).resolve().parents[1] / "data" / "flip_clock_digits.bin"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("font", type=Path, help="NotoSans-Bold.ttf (see font license)")
    args = parser.parse_args()
    if hashlib.sha256(args.font.read_bytes()).hexdigest() != FONT_SHA256:
        parser.error("font does not match the SHA-256 in data/flip_clock_digits.OFL.txt")

    font = ImageFont.truetype(str(args.font), 320)
    images = []
    for digit in "0123456789":
        image = Image.new("L", (200, 400))
        ImageDraw.Draw(image).text((0, 0), digit, font=font, fill=255)
        images.append(image)

    boxes = [image.getbbox() for image in images]
    if any(box is None for box in boxes):
        raise ValueError("font contains an empty digit")
    bounds = (
        min(box[0] for box in boxes),
        min(box[1] for box in boxes),
        max(box[2] for box in boxes),
        max(box[3] for box in boxes),
    )

    glyphs = []
    for image in images:
        pixels = image.crop(bounds).resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS)
        glyph = bytearray()
        for y in range(HEIGHT):
            alpha = [min(15, (pixels.getpixel((x, y)) * 15 + 127) // 255)
                     for x in range(WIDTH)]
            start = 0
            while start < WIDTH:
                end = start + 1
                while end < WIDTH and end - start < 16 and alpha[end] == alpha[start]:
                    end += 1
                glyph.append((alpha[start] << 4) | (end - start - 1))
                start = end
        glyphs.append(glyph)

    offsets = [11 * 4]
    for glyph in glyphs:
        offsets.append(offsets[-1] + len(glyph))
    OUTPUT.write_bytes(struct.pack("<11I", *offsets) + b"".join(glyphs))
    print(f"Wrote {OUTPUT} ({offsets[-1]} bytes)")


if __name__ == "__main__":
    main()
