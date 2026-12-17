#!/usr/bin/env python3
import struct, sys, zlib

raw_path, png_path = sys.argv[1], sys.argv[2]
w = int(sys.argv[3]) if len(sys.argv) > 3 else 720
h = int(sys.argv[4]) if len(sys.argv) > 4 else 1640

raw = open(raw_path, "rb").read()
assert len(raw) >= w * h * 4, f"raw too small: {len(raw)}"

rows = []
for y in range(h):
    off = y * w * 4
    sl = raw[off : off + w * 4]
    row = bytearray(1 + w * 3)
    row[0] = 0
    # Little-endian 0xAARRGGBB (BGRA bytes: B=0, G=1, R=2, A=3)
    row[1::3] = sl[2::4]
    row[2::3] = sl[1::4]
    row[3::3] = sl[0::4]
    rows.append(bytes(row))

def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b"")
open(png_path, "wb").write(png)
print(f"Wrote {png_path} ({w}x{h}, {len(png)} bytes)")
