#!/usr/bin/env python3
"""Generate a crisp 8x16 ASCII bitmap font header (0x20..0x7e) from Linux PSF console font."""
import gzip, glob, struct, sys

out_path = sys.argv[1]

def load_psf16():
    candidates = [
        "/usr/share/consolefonts/Uni2-VGA16.psf.gz",
        "/usr/share/consolefonts/Lat15-VGA16.psf.gz",
        "/usr/share/consolefonts/Arabic-VGA16.psf.gz",
    ] + sorted(glob.glob("/usr/share/consolefonts/*VGA16.psf.gz"))
    for p in candidates:
        try:
            raw = gzip.open(p, "rb").read()
        except OSError:
            continue
        # PSF1: magic 0x36 0x04, mode, charsize
        if raw[:2] == b"\x36\x04" and raw[3] == 16:
            glyphs = [list(raw[4 + ch * 16 : 4 + (ch + 1) * 16]) for ch in range(0x20, 0x7f)]
            print(f"Loaded PSF1 8x16 font from {p}")
            return glyphs
        # PSF2: magic 72 b5 4a 86
        if raw[:4] == b"\x72\xb5\x4a\x86":
            ver, hdrsz, flags, length, charsz, height, width = struct.unpack_from("<IIIIIII", raw, 4)
            if height == 16 and width == 8 and charsz == 16:
                glyphs = [list(raw[hdrsz + ch * 16 : hdrsz + (ch + 1) * 16]) for ch in range(0x20, 0x7f)]
                print(f"Loaded PSF2 8x16 font from {p}")
                return glyphs
    raise RuntimeError("No 8x16 PSF font found")

glyphs = load_psf16()
with open(out_path, "w") as f:
    f.write("#ifndef FONT8X16_H\n#define FONT8X16_H\n")
    f.write("static const unsigned char font8x16[95][16] = {\n")
    for idx, rows in enumerate(glyphs):
        hexes = ", ".join(f"0x{b:02x}" for b in rows)
        f.write(f"    {{ {hexes} }}, /* 0x{idx+0x20:02x} */\n")
    f.write("};\n#endif\n")
print(f"Generated {out_path} ({len(glyphs)} glyphs)")
