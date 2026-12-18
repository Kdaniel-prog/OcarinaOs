#!/usr/bin/env python3
"""Writes the OcarinaOs logo tile as a toolkit image: "OCIM", width, height, premultiplied ARGB pixels (docs/desktop/compositor.md)."""
import argparse
import struct
from PIL import Image, ImageDraw

LOGO_SOURCE = "docs/design/ocarina-logo-source.png"
LOGO_CENTER = (836, 447)     # middle of the rounded tile in the source image, as in tools/make_splash_assets.py
LOGO_TILE_HALF = 262
CORNER_RADIUS = 0.24         # .ocarina-logo border-radius in docs/design/mockups.css
SUPERSAMPLE = 4


def logo_tile(size):
    left, top = LOGO_CENTER[0] - LOGO_TILE_HALF, LOGO_CENTER[1] - LOGO_TILE_HALF
    tile = Image.open(LOGO_SOURCE).convert("RGB").crop((left, top, left + 2 * LOGO_TILE_HALF, top + 2 * LOGO_TILE_HALF))
    tile = tile.resize((size, size), Image.LANCZOS).convert("RGBA")
    mask = Image.new("L", (size * SUPERSAMPLE, size * SUPERSAMPLE), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, size * SUPERSAMPLE - 1, size * SUPERSAMPLE - 1),
                                           radius=round(size * SUPERSAMPLE * CORNER_RADIUS), fill=255)
    tile.putalpha(mask.resize((size, size), Image.LANCZOS))
    return tile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--size", type=int, required=True)
    parser.add_argument("--output", required=True)
    arguments = parser.parse_args()
    tile = logo_tile(arguments.size)
    pixels = bytearray()
    for red, green, blue, alpha in tile.getdata():
        pixels += struct.pack("<I", (alpha << 24) | ((red * alpha // 255) << 16) | ((green * alpha // 255) << 8) | (blue * alpha // 255))
    with open(arguments.output, "wb") as output:
        output.write(b"OCIM" + struct.pack("<II", arguments.size, arguments.size) + pixels)


if __name__ == "__main__":
    main()
