"""Convert the renderer's 128x64 PGM frames to scaled PNGs (stdlib only).

Usage: pgm2png.py <scale> <file.pgm>...  -> writes <file>.png next to each input.
"""
import struct
import sys
import zlib

FG = (255, 255, 255)
BG = (0, 0, 0)
GRID = (24, 24, 24)  # gap between pixels, mimics the OLED dot pattern


def read_pgm(path):
    data = open(path, "rb").read()
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def png(path, w, h, rows):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    raw = b"".join(b"\x00" + bytes(r) for r in rows)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(chunk(b"IEND", b""))


def main():
    scale = int(sys.argv[1])
    for path in sys.argv[2:]:
        w, h, pix = read_pgm(path)
        rows = []
        for y in range(h * scale):
            row = []
            for x in range(w * scale):
                gap = scale >= 4 and (x % scale == scale - 1 or y % scale == scale - 1)
                on = pix[(y // scale) * w + x // scale]
                row.extend(FG if on and not gap else GRID if gap else BG)
            rows.append(row)
        png(path[:-4] + ".png", w * scale, h * scale, rows)


main()
