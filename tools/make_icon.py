#!/usr/bin/env python3
"""Generates apps/WiiTTP/icon.png (128x48, the Homebrew Channel icon size) with no dependencies."""
import struct
import sys
import zlib
from pathlib import Path

W, H = 128, 48

GLYPHS = {
    "W": ["10001", "10001", "10001", "10101", "10101", "11011", "10001"],
    "i": ["00100", "00000", "01100", "00100", "00100", "00100", "01110"],
    "T": ["11111", "00100", "00100", "00100", "00100", "00100", "00100"],
    "P": ["11110", "10001", "10001", "11110", "10000", "10000", "10000"],
}


def render():
    px = [[(0, 0, 0, 0)] * W for _ in range(H)]
    # rounded gradient card
    for y in range(H):
        for x in range(W):
            r = 8
            cx = min(max(x, r), W - 1 - r)
            cy = min(max(y, r), H - 1 - r)
            if (x - cx) ** 2 + (y - cy) ** 2 > r * r:
                continue
            t = y / (H - 1)
            px[y][x] = (int(10 + 20 * t), int(127 - 60 * t), int(194 - 70 * t), 255)

    text, scale, gap = "WiiTTP", 3, 3
    width = len(text) * 5 * scale + (len(text) - 1) * gap
    ox, oy = (W - width) // 2, 6
    for i, ch in enumerate(text):
        g = GLYPHS[ch]
        gx = ox + i * (5 * scale + gap)
        for gy, row in enumerate(g):
            for gxx, bit in enumerate(row):
                if bit != "1":
                    continue
                for dy in range(scale):
                    for dx in range(scale):
                        px[oy + gy * scale + dy][gx + gxx * scale + dx] = (255, 255, 255, 255)

    # two transfer arrows under the text
    y0 = 36
    for k in range(18):
        for t in range(2):
            px[y0 + t][46 + k] = (255, 255, 255, 230)
            px[y0 + 6 + t][64 + k] = (255, 255, 255, 230)
    for d in range(4):
        for t in range(2):
            px[y0 - d + t][63 - d] = (255, 255, 255, 230)
            px[y0 + d + t][63 - d] = (255, 255, 255, 230)
            px[y0 + 6 - d + t][64 + d] = (255, 255, 255, 230)
            px[y0 + 6 + d + t][64 + d] = (255, 255, 255, 230)
    return px


def png(px):
    raw = b"".join(b"\x00" + b"".join(struct.pack("BBBB", *p) for p in row) for row in px)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


if __name__ == "__main__":
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "apps/WiiTTP/icon.png"
    out.write_bytes(png(render()))
    print(f"wrote {out}")
