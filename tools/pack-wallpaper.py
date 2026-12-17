#!/usr/bin/env python3
"""Encode the native XRGB export losslessly, not the larger design master."""
from pathlib import Path
import struct
import sys
import zlib


def chunk(kind, payload):
    return (struct.pack(">I", len(payload)) + kind + payload
            + struct.pack(">I", zlib.crc32(kind + payload)))


def encode(raw):
    width, height = struct.unpack_from("<II", raw)
    pixels = raw[8:]
    if (not 0 < width <= 4096 or not 0 < height <= 4096 or
            len(pixels) != width * height * 4 or any(pixels[3::4])):
        raise ValueError("expected a packed XRGB wallpaper")
    # PNG Sub: store the difference from the pixel to the left. This is
    # especially effective for gradients and cheap for Glyph to reverse.
    rows = bytearray()
    for y in range(height):
        row = pixels[y * width * 4:(y + 1) * width * 4]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
        rows.append(1)
        rows.extend(rgb[:3])
        rows.extend((a - b) & 255 for a, b in zip(rgb[3:], rgb))
    header = struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


if __name__ == "__main__":
    Path(sys.argv[2]).write_bytes(encode(Path(sys.argv[1]).read_bytes()))
