#!/usr/bin/env python3
"""Draws the app icon (own drawing, no game art) into this folder's icons/: a keyhole with a red glow on a dark
checkerboard. Plain Python for the drawing, ffmpeg for the sizes; run only to change it."""
import math
import struct
import subprocess
import zlib
from pathlib import Path

N = 1024
SIZES = {"AppIcon60x60@2x.png": 120, "AppIcon60x60@3x.png": 180,
         "AppIcon76x76@2x~ipad.png": 152, "AppIcon83.5x83.5@2x~ipad.png": 167}


def pixel(x, y):
    # A floor of tiles seen from above, darker towards the edges.
    tile = (x // 128 + y // 128) % 2
    d = math.hypot(x - N / 2, y - N / 2) / (N * 0.72)
    shade = max(0.0, 1.0 - d * d)
    r, g, b = (26, 40, 58) if tile else (12, 18, 30)
    r, g, b = r * shade, g * shade, b * shade
    # The keyhole: a circle on a widening shaft.
    cx, cy, rad = N / 2, 400, 150
    in_circle = math.hypot(x - cx, y - cy) <= rad
    t = (y - cy) / 420.0
    in_shaft = 0 <= t <= 1 and abs(x - cx) <= 70 + 90 * t
    glow = math.exp(-((math.hypot(x - cx, (y - 520) * 0.8) / 330) ** 2))
    r, g, b = r + 150 * glow, g + 20 * glow, b + 24 * glow
    if in_circle or in_shaft:
        k = 1.0 - min(1.0, math.hypot(x - cx, y - 470) / 420) * 0.5
        r, g, b = 255 * k, 232 * k, 190 * k
    return bytes((min(255, int(r)), min(255, int(g)), min(255, int(b))))


def png(path, rows):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    raw = b"".join(b"\0" + row for row in rows)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", N, N, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


here = Path(__file__).parent
out = here / "icons"
out.mkdir(exist_ok=True)
big = out / "icon-1024.png"
png(big, [b"".join(pixel(x, y) for x in range(N)) for y in range(N)])
for name, size in SIZES.items():
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", str(big), "-vf", f"scale={size}:{size}:flags=lanczos",
                    str(out / name)], check=True)
big.rename(here / "icon-1024.png")
