#!/usr/bin/env python3
"""
Ad-hoc Mach-O 64-bit (ARM64) codesigner with embedded XML entitlements.
Writes a valid Apple LC_CODE_SIGNATURE (CSMAGIC_EMBEDDED_SIGNATURE) containing:
  - CSSLOT_CODEDIRECTORY (SHA-256 page hashes + special slot -5 entitlements hash, CS_ADHOC)
  - CSSLOT_ENTITLEMENTS (CSMAGIC_EMBEDDED_ENTITLEMENTS XML plist)
Compatible with XNU/miniamfi entitlement queries on iOS 16.5 without external ldid.
"""
import hashlib
import os
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D

CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xFADE7171

CSSLOT_CODEDIRECTORY = 0
CSSLOT_ENTITLEMENTS = 5

CS_ADHOC = 0x00000002
CS_HASHTYPE_SHA256 = 2
PAGE_SHIFT = 12
PAGE_SIZE = 1 << PAGE_SHIFT


def align_up(val, align):
    return (val + align - 1) & ~(align - 1)


def sign_macho(bin_path, ent_path=None, identifier=None):
    with open(bin_path, "rb") as f:
        data = bytearray(f.read())

    if len(data) < 32:
        raise ValueError("File too small to be Mach-O")

    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<IIIIIIII", data, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f"Not a 64-bit little-endian Mach-O (magic={magic:#x})")

    off = 32
    linkedit_off = None
    first_sect_off = len(data)
    cs_lc_off = None
    cs_dataoff = None

    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].split(b"\x00", 1)[0]
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, sflags = struct.unpack_from(
                "<QQQQIIII", data, off + 24
            )
            if segname == b"__LINKEDIT":
                linkedit_off = off
            sect_off = off + 72
            for _s in range(nsects):
                soff = struct.unpack_from("<I", data, sect_off + 48)[0]
                if soff != 0 and soff < first_sect_off:
                    first_sect_off = soff
                sect_off += 80
        elif cmd == LC_CODE_SIGNATURE:
            cs_lc_off = off
            cs_dataoff, _cs_datasize = struct.unpack_from("<II", data, off + 8)
        off += cmdsize

    if linkedit_off is None:
        raise ValueError("No __LINKEDIT segment found")

    if cs_lc_off is not None:
        code_limit = cs_dataoff
        del data[code_limit:]
    else:
        header_end = 32 + sizeofcmds
        if header_end + 16 > first_sect_off:
            raise ValueError("Not enough header padding to insert LC_CODE_SIGNATURE")
        cs_lc_off = header_end
        ncmds += 1
        sizeofcmds += 16
        struct.pack_into("<II", data, 16, ncmds, sizeofcmds)
        code_limit = align_up(len(data), 16)
        data.extend(b"\x00" * (code_limit - len(data)))

    ident_bytes = (identifier or os.path.basename(bin_path)).encode("utf-8") + b"\x00"
    ent_blob = b""
    ent_hash = None
    if ent_path:
        with open(ent_path, "rb") as ef:
            ent_xml = ef.read()
        ent_blob = struct.pack(">II", CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(ent_xml)) + ent_xml
        ent_hash = hashlib.sha256(ent_blob).digest()

    n_special = 5 if ent_blob else 0
    n_code_slots = (code_limit + PAGE_SIZE - 1) // PAGE_SIZE
    hash_size = 32

    # Compute exact CodeDirectory size (version 0x20400, 44-byte header)
    cd_hdr_size = 44
    ident_offset = cd_hdr_size
    hash_offset = ident_offset + len(ident_bytes) + n_special * hash_size
    cd_size = hash_offset + n_code_slots * hash_size

    # SuperBlob: 12-byte header + N * 8-byte BlobIndex + CodeDirectory + [Entitlements]
    n_blobs = 2 if ent_blob else 1
    sb_hdr_size = 12 + n_blobs * 8
    cd_blob_off = sb_hdr_size
    ent_blob_off = cd_blob_off + cd_size
    sb_size = ent_blob_off + len(ent_blob)

    # Update __LINKEDIT and LC_CODE_SIGNATURE BEFORE hashing code pages!
    vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, linkedit_off + 24)
    new_filesize = (code_limit + sb_size) - fileoff
    new_vmsize = align_up(new_filesize, 0x4000)
    struct.pack_into("<QQ", data, linkedit_off + 32, new_vmsize, fileoff)
    struct.pack_into("<Q", data, linkedit_off + 48, new_filesize)
    struct.pack_into("<IIII", data, cs_lc_off, LC_CODE_SIGNATURE, 16, code_limit, sb_size)

    # Hash code pages [0 .. code_limit)
    code_hashes = bytearray()
    for p in range(n_code_slots):
        s = p * PAGE_SIZE
        e = min(s + PAGE_SIZE, code_limit)
        code_hashes.extend(hashlib.sha256(data[s:e]).digest())

    # Special slots in reverse order: -n_special .. -1
    special_hashes = bytearray()
    if n_special:
        special_hashes.extend(ent_hash)           # slot -5: CSSLOT_ENTITLEMENTS
        special_hashes.extend(b"\x00" * (4 * 32)) # slots -4..-1: unused

    cd = struct.pack(
        ">IIIIIIIIIBBBBI",
        CSMAGIC_CODEDIRECTORY,
        cd_size,
        0x00020001,      # version 2.0.1 (44 bytes)
        CS_ADHOC,
        hash_offset,
        ident_offset,
        n_special,
        n_code_slots,
        code_limit,
        hash_size,
        CS_HASHTYPE_SHA256,
        0,               # platform
        PAGE_SHIFT,
        0,               # spare2
    )
    assert len(cd) == 44
    cd_full = cd + ident_bytes + bytes(special_hashes) + bytes(code_hashes)
    assert len(cd_full) == cd_size

    sb = bytearray()
    sb.extend(struct.pack(">III", CSMAGIC_EMBEDDED_SIGNATURE, sb_size, n_blobs))
    sb.extend(struct.pack(">II", CSSLOT_CODEDIRECTORY, cd_blob_off))
    if ent_blob:
        sb.extend(struct.pack(">II", CSSLOT_ENTITLEMENTS, ent_blob_off))
    sb.extend(cd_full)
    if ent_blob:
        sb.extend(ent_blob)
    assert len(sb) == sb_size

    data.extend(sb)
    with open(bin_path, "wb") as f:
        f.write(data)
    print(f"adhoc_sign: signed {bin_path} ({code_limit} code bytes, {sb_size} sig bytes, ent={'yes' if ent_blob else 'no'})")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <macho-binary> [entitlements.plist] [identifier]")
        sys.exit(1)
    sign_macho(
        sys.argv[1],
        sys.argv[2] if len(sys.argv) > 2 else None,
        sys.argv[3] if len(sys.argv) > 3 else None,
    )
