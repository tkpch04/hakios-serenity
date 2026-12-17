#!/usr/bin/env python3
"""
Repack build/payload_mali.bin by replacing the 'kernel' entry in build/payload_open.bin
with build/hakios-kernel-mali (preserving ramdisk, cmdline, kernel.ver, etc.).
"""
import struct
import sys

def main():
    base_path = sys.argv[1]
    kern_path = sys.argv[2]
    out_path  = sys.argv[3]

    d = open(base_path, "rb").read()
    magic, total = struct.unpack_from("<II", d, 0)
    assert magic == 0x50554e58, f"Bad XNUP magic: {hex(magic)}"

    pos = 8
    entries = []
    while pos < 8 + total:
        name, sz, _ = struct.unpack_from("<16sII", d, pos)
        nm = name.split(b"\0", 1)[0].decode("ascii", "replace")
        blob = d[pos + 24 : pos + 24 + sz]
        entries.append((nm, blob))
        pos += 24 + ((sz + 15) & ~15)

    kdata = open(kern_path, "rb").read()
    out = bytearray()
    for nm, blob in entries:
        if nm == "kernel":
            blob = kdata
        padded = blob + b"\0" * ((-len(blob)) % 16)
        out += struct.pack("<16sII", nm.encode("ascii"), len(blob), 0) + padded

    full = struct.pack("<II", magic, len(out)) + out
    open(out_path, "wb").write(full)
    print(f"Packed {out_path}: {len(full):,} bytes (kernel={len(kdata):,} bytes)")

if __name__ == "__main__":
    main()
