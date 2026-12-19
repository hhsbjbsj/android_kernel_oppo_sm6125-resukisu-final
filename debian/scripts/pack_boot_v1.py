#!/usr/bin/env python3
"""Pure-Python Android Boot Image v1 packer for OPPO A11x (PCHM30 / SM6125)."""
import argparse, hashlib, struct, os

BOOT_MAGIC = b"ANDROID!"
HEADER_SIZE_V1 = 1648

def pad_page(data: bytes, pagesize: int) -> bytes:
    rem = len(data) % pagesize
    return data if rem == 0 else data + b"\x00" * (pagesize - rem)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--ramdisk", required=True)
    ap.add_argument("--cmdline", required=True)
    ap.add_argument("--base", type=lambda x: int(x, 0), default=0x00000000)
    ap.add_argument("--kernel_offset", type=lambda x: int(x, 0), default=0x00008000)
    ap.add_argument("--ramdisk_offset", type=lambda x: int(x, 0), default=0x01000000)
    ap.add_argument("--second_offset", type=lambda x: int(x, 0), default=0x00000000)
    ap.add_argument("--tags_offset", type=lambda x: int(x, 0), default=0x00000100)
    ap.add_argument("--pagesize", type=int, default=4096)
    ap.add_argument("--os_version", type=lambda x: int(x, 0), default=0x16000165)
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args()

    kernel = open(args.kernel, "rb").read()
    ramdisk = open(args.ramdisk, "rb").read()
    cmdline_bytes = args.cmdline.encode("ascii")
    assert len(cmdline_bytes) < 512, "cmdline too long"

    kernel_addr = args.base + args.kernel_offset
    ramdisk_addr = args.base + args.ramdisk_offset
    second_addr = args.base + args.second_offset
    tags_addr = args.base + args.tags_offset

    # Standard AOSP bootimg v1 SHA1 ID
    h = hashlib.sha1()
    h.update(kernel)
    h.update(struct.pack("<I", len(kernel)))
    h.update(ramdisk)
    h.update(struct.pack("<I", len(ramdisk)))
    h.update(b"")
    h.update(struct.pack("<I", 0))
    # recovery_dtbo (empty for v1 boot)
    h.update(b"")
    h.update(struct.pack("<I", 0))
    boot_id = h.digest().ljust(32, b"\x00")

    hdr = bytearray()
    hdr += BOOT_MAGIC
    hdr += struct.pack(
        "<IIIIIIIIII",
        len(kernel),
        kernel_addr,
        len(ramdisk),
        ramdisk_addr,
        0,                  # second_size
        second_addr,
        tags_addr,
        args.pagesize,
        1,                  # header_version = 1
        args.os_version,    # 0x16000165 = Android 11.0.0 / 2022-05
    )
    hdr += b"\x00" * 16                             # board name[16]
    hdr += cmdline_bytes.ljust(512, b"\x00")        # cmdline[512]
    hdr += boot_id                                  # id[32]
    hdr += b"\x00" * 1024                           # extra_cmdline[1024]
    hdr += struct.pack("<IQI", 0, 0, HEADER_SIZE_V1) # recovery_dtbo_size, offset, header_size
    assert len(hdr) == HEADER_SIZE_V1, f"Header len mismatch: {len(hdr)}"

    out = pad_page(bytes(hdr), args.pagesize) + pad_page(kernel, args.pagesize) + pad_page(ramdisk, args.pagesize)
    with open(args.output, "wb") as f:
        f.write(out)
    print(f"Packed Android Boot v1: {args.output} ({len(out):,} bytes, kernel={len(kernel):,}, ramdisk={len(ramdisk):,})")

if __name__ == "__main__":
    main()
