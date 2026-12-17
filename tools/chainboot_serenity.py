#!/usr/bin/env python3
"""
Build an AOSP boot image v4 for Redmi A5 (serenity) chaining sprdloader in front
of the stock Android ARM64 kernel Image, with an optional "XNUP" payload appended.

Preserves and relocates the AVB0 descriptor and updates the 64-byte AVBf footer
so Unisoc U-Boot's get_vbmeta_form_partition parses the partition cleanly.
"""
import struct
import sys

CHAIN_OFFSET = 0x40000
BOOT_PART_SIZE = 64 << 20  # 64 MiB
PAGE_SIZE = 4096

def align(n, a):
    return (n + a - 1) & ~(a - 1)

def pad(b, a):
    rem = (-len(b)) % a
    return b + (b"\0" * rem)

def main():
    if len(sys.argv) < 4:
        print("Usage: chainboot_serenity.py <stock_boot_b.img> <sprdloader.bin> <out_boot_b.img> [payload.bin]")
        sys.exit(1)

    stock_path, loader_path, out_path = sys.argv[1:4]
    payload = open(sys.argv[4], "rb").read() if len(sys.argv) > 4 else b""

    d = open(stock_path, "rb").read()
    assert len(d) == BOOT_PART_SIZE, f"Expected 64 MiB boot image, got {len(d)}"
    assert d[:8] == b"ANDROID!", "Not an Android boot image"

    ksize, rsize, osv, hdrsize = struct.unpack_from("<IIII", d, 8)
    hver, sigsize = struct.unpack_from("<II", d, 40)
    assert hver == 4 and rsize == 0, f"Unexpected header v{hver} rsize={rsize}"

    header = bytearray(d[:PAGE_SIZE])
    android_img = d[PAGE_SIZE : PAGE_SIZE + ksize]
    assert android_img[0x38:0x3c] == b"ARM\x64", "Stock kernel is not a raw ARM64 Image"
    linux_image_size, = struct.unpack_from("<Q", android_img, 0x10)

    # Extract original AVB0 metadata + AVBf footer
    footer = bytearray(d[-64:])
    fmagic, fmaj, fmin, orig_img_sz, vb_off, vb_sz = struct.unpack(">4sIIQQQ", footer[:36])
    assert fmagic == b"AVBf", "Missing AVBf footer"
    avb0_blob = d[vb_off : vb_off + vb_sz]
    assert avb0_blob[:4] == b"AVB0", "Missing AVB0 struct at vb_off"

    loader = bytearray(open(loader_path, "rb").read())
    assert loader[0x38:0x3c] == b"ARM\x64", "sprdloader has no ARM64 Image header"
    assert len(loader) <= CHAIN_OFFSET, f"sprdloader too big: {len(loader)} > {CHAIN_OFFSET}"

    payload_off = CHAIN_OFFSET + align(len(android_img), 16) if payload else 0
    total_mem = max(CHAIN_OFFSET + linux_image_size, payload_off + len(payload))
    struct.pack_into("<Q", loader, 0x10, align(total_mem, 0x100000))  # image_size
    struct.pack_into("<Q", loader, 0x28, len(android_img))            # res2: Android Image bytes
    struct.pack_into("<Q", loader, 0x30, payload_off)                 # res3: XNUP payload offset

    new_kernel = bytes(loader) + b"\0" * (CHAIN_OFFSET - len(loader)) + android_img
    if payload:
        new_kernel = pad(new_kernel, 16) + payload

    new_ksize = len(new_kernel)
    new_vb_off = PAGE_SIZE + align(new_ksize, PAGE_SIZE)
    max_vb_off = BOOT_PART_SIZE - 64 - align(vb_sz, PAGE_SIZE)
    assert new_vb_off <= max_vb_off, f"Image too large for 64 MiB boot_b: {new_vb_off} > {max_vb_off}"

    # Update AOSP v4 header kernel_size
    struct.pack_into("<I", header, 8, new_ksize)

    # Update AVBf footer pointers to relocated AVB0 struct
    struct.pack_into(">QQ", footer, 12, new_vb_off, new_vb_off)

    out = bytearray(BOOT_PART_SIZE)
    out[0:PAGE_SIZE] = header
    out[PAGE_SIZE : PAGE_SIZE + new_ksize] = new_kernel
    out[new_vb_off : new_vb_off + vb_sz] = avb0_blob
    out[-64:] = footer

    open(out_path, "wb").write(out)
    print(f"Built {out_path}:")
    print(f"  sprdloader  : {len(loader):,} bytes")
    print(f"  Android img : {len(android_img):,} bytes (at +{hex(CHAIN_OFFSET)})")
    print(f"  XNUP payload: {len(payload):,} bytes (at +{hex(payload_off)})")
    print(f"  new ksize   : {new_ksize:,} bytes ({new_ksize / (1024*1024):.2f} MiB)")
    print(f"  AVB0 reloc  : {hex(new_vb_off)} (free tail: {(BOOT_PART_SIZE - 64 - new_vb_off - vb_sz) / (1024*1024):.2f} MiB)")

if __name__ == "__main__":
    main()
