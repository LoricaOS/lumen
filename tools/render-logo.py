#!/usr/bin/env python3
"""Export the desktop logo and badge from the original vector drawing.

Artwork only: pip install resvg-py==0.2.6 Pillow==12.2.0
Committed exports keep normal builds independent of drawing tools.
"""
import argparse
import io
from pathlib import Path
import struct
import xml.etree.ElementTree as ET

from PIL import Image
from resvg_py import svg_to_bytes

ASSETS = Path(__file__).resolve().parents[1] / "assets"
ET.register_namespace("", "http://www.w3.org/2000/svg")


def render(svg, width, height):
    png = svg_to_bytes(svg_string=svg, width=width*4, height=height*4)
    image = Image.open(io.BytesIO(png)).convert("RGBA")
    return image.resize((width, height), Image.Resampling.BOX)


def png(image):
    data = io.BytesIO()
    image.save(data, format="PNG")
    return data.getvalue()


def exports():
    logo = ET.parse(ASSETS / "logo.svg").getroot()
    # The greeter and Setup both use the reverse version over the wallpaper.
    for name, color in (("fold", "#ffffff"), ("ridge", "#c2cbff"),
                        ("sun", "#ffcf92"), ("lettering", "#ffffff")):
        logo.find(f".//*[@id='{name}']").set("fill", color)
    image = render(ET.tostring(logo, encoding="unicode"), 960, 180)
    yield "logo.png", png(image)
    yield "logo.raw", struct.pack("<II", *image.size) + image.tobytes("raw", "BGRA")

    # Keep the rounded tile and indigo family of the other desktop icons.
    # Glyph's PNG icon reader treats pure black (not alpha) as transparent.
    mark = ET.tostring(logo.find(".//*[@id='mark']"), encoding="unicode")
    badge = f"""<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="tile" x1=".5" y1="0" x2=".35" y2="1">
          <stop stop-color="#8995ff"/>
          <stop offset=".65" stop-color="#5851c2"/>
          <stop offset="1" stop-color="#413799"/>
        </linearGradient>
      </defs>
      <rect x="3" y="3" width="94" height="94" rx="23" fill="url(#tile)"/>
      <g transform="translate(11 11) scale(.78)">{mark}</g>
    </svg>"""
    tile = render(badge, 192, 192)
    tile.putalpha(tile.getchannel("A").point(lambda a: 255 if a >= 128 else 0))
    canvas = Image.new("RGB", tile.size)
    canvas.paste(tile, mask=tile.getchannel("A"))
    yield "LoricaOS.png", png(canvas)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    for filename, data in exports():
        path = ASSETS / filename
        if args.check:
            if path.read_bytes() != data:
                raise SystemExit(f"Stale export: {path}")
        else:
            path.write_bytes(data)
