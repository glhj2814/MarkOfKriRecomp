#!/usr/bin/env python3
"""Draws the installer's side picture for build_installer.py:  python make_art.py <icon> <welcome.bmp>   (needs Pillow)

Mist, a band of teeth in the port's blues, and the port's icon (launcher/assets/MarkOfKri.ico, our own drawing). None of it
is artwork of the game.
"""
import math
import struct
import sys
from pathlib import Path

from PIL import Image

MIST, NIGHT, DEEP, CYAN = (43, 43, 61), (18, 18, 32), (23, 84, 178), (92, 194, 237)


def mix(a, b, t):
    t = min(1.0, max(0.0, t))
    return tuple(x + (y - x) * t for x, y in zip(a, b))


def make_welcome(path, icon_file, width=328, height=628):
    """Twice the size NSIS shows at 100 %, so it stays sharp on dense screens."""
    icon, left, top = Image.open(icon_file).convert('RGBA').resize((224, 224), Image.LANCZOS), 70, 80
    out = bytearray()
    for y in reversed(range(height)):
        row = bytearray()
        v = y / height
        for x in range(width):
            cloud = math.sin(v * 9 + math.sin(x / width * 3) * 0.9) * 0.5 + 0.5
            colour = mix(mix(NIGHT, MIST, 0.4 + 0.6 * cloud), (88, 90, 126), 0.35 * cloud * (1 - v))
            tooth = 14 + 22 * (1 - abs(2 * (y / 44 % 1) - 1))
            if x < tooth:
                colour = mix(CYAN, DEEP, v)
            if 0 <= x - left < 224 and 0 <= y - top < 224:
                *mark, alpha = icon.getpixel((x - left, y - top))
                colour = mix(colour, mark, alpha / 255)
            row += bytes(round(c) for c in reversed(colour))
        out += row + bytes(-len(row) % 4)
    head = struct.pack('<IiiHHIIiiII', 40, width, height, 1, 24, 0, len(out), 5669, 5669, 0, 0)
    path.write_bytes(b'BM' + struct.pack('<IHHI', 54 + len(out), 0, 0, 54) + head + bytes(out))


if __name__ == '__main__':
    make_welcome(Path(sys.argv[2]), sys.argv[1])
