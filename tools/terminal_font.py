# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Bake a grayscale Fira Code strike for the single-cell terminal rasterizer."""
import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def bake(font_file, size, output):
    font = ImageFont.truetype(str(font_file), size, layout_engine=ImageFont.Layout.BASIC)
    width = round(font.getlength("M"))
    ascent, descent = font.getmetrics()
    height = ascent + descent
    if not width or width > 255 or height > 255:
        raise ValueError("cell dimensions must fit the strike header")
    # Preserve all four ranges of the firmware console. The fallback is '?'.
    scalars = [*range(32, 127), *range(160, 256), *range(0x2500, 0x25a0)]
    with output.open("wb") as stream:
        stream.write(bytes((width, height)))
        for scalar in scalars:
            cell = Image.new("L", (width, height))
            ImageDraw.Draw(cell).text((0, ascent), chr(scalar), font=font, fill=255, anchor="ls")
            stream.write(cell.tobytes())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("size", type=int)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    bake(args.input, args.size, args.output)
