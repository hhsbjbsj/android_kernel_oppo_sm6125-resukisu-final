#!/usr/bin/env python3
"""Lossless Android boot.img (header v1) repacker for PCHM30 Stage 2 fastboot boot testing.

Reuses the exact stock/Run152 boot header metadata and ramdisk, swapping ONLY the kernel payload
with our GKI 6.12 Image.gz-dtb and ensuring 'androidboot.selinux=permissive' in cmdline.
Never flashes any partition — intended exclusively for non-destructive `fastboot boot`.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path


def align(n: int, page: int) -> int:
    return ((n + page - 1) // page) * page


def pad(b: bytes, page: int) -> bytes:
    rem = len(b) % page
    return b if rem == 0 else b + (b"\x00" * (page - rem))


def repack_v1(base_boot: Path, kernel_gz_dtb: Path, out_boot: Path, extra_cmdline: str) -> None:
    raw = base_boot.read_bytes()
    if raw[:8] != b"ANDROID!":
        raise SystemExit(f"[FATAL] Not an Android boot.img: {base_boot}")

    (k_sz, k_addr, r_sz, r_addr, s_sz, s_addr, tags_addr, page_size, hdr_ver, os_ver) = struct.unpack_from("<10I", raw, 8)
    if hdr_ver != 1:
        raise SystemExit(f"[FATAL] Expected boot header_version=1, found {hdr_ver}")

    name_bytes = raw[48:64]
    base_cmd = (raw[64:576].split(b"\x00", 1)[0] + raw[608:1632].split(b"\x00", 1)[0]).decode("ascii", "replace").strip()
    rec_dtbo_sz, rec_dtbo_off, hdr_sz = struct.unpack_from("<IQI", raw, 1632)

    # Extract original ramdisk, second, recovery_dtbo intact
    k_off = page_size
    r_off = k_off + align(k_sz, page_size)
    s_off = r_off + align(r_sz, page_size)
    dtbo_off = s_off + align(s_sz, page_size)

    ramdisk = raw[r_off : r_off + r_sz]
    second = raw[s_off : s_off + s_sz]
    rec_dtbo = raw[dtbo_off : dtbo_off + rec_dtbo_sz]

    new_kernel = kernel_gz_dtb.read_bytes()
    if len(new_kernel) < 4 * 1024 * 1024:
        raise SystemExit(f"[FATAL] Kernel payload too small: {len(new_kernel)} bytes")

    cmd_parts = [p for p in base_cmd.split() if not p.startswith("androidboot.selinux=")]
    for tok in extra_cmdline.split():
        if tok not in cmd_parts:
            cmd_parts.append(tok)
    final_cmd = " ".join(cmd_parts).encode("ascii")
    if len(final_cmd) > 511 + 1023:
        raise SystemExit("[FATAL] Combined cmdline exceeds Android boot v1 limit")
    cmd_main = final_cmd[:511].ljust(512, b"\x00")
    cmd_extra = final_cmd[511:].ljust(1024, b"\x00")

    # Compute SHA-1 boot id (standard mkbootimg v1 layout)
    sha = hashlib.sha1()
    for blob, sz in ((new_kernel, len(new_kernel)), (ramdisk, r_sz), (second, s_sz)):
        sha.update(blob)
        sha.update(struct.pack("<I", sz))
    if rec_dtbo_sz > 0:
        sha.update(rec_dtbo)
        sha.update(struct.pack("<I", rec_dtbo_sz))
    boot_id = sha.digest().ljust(32, b"\x00")

    new_dtbo_off = (page_size + align(len(new_kernel), page_size) + align(r_sz, page_size) + align(s_sz, page_size)) if rec_dtbo_sz else 0

    header = bytearray(page_size)
    header[0:8] = b"ANDROID!"
    struct.pack_into(
        "<10I",
        header,
        8,
        len(new_kernel),
        k_addr,
        r_sz,
        r_addr,
        s_sz,
        s_addr,
        tags_addr,
        page_size,
        1,
        os_ver,
    )
    header[48:64] = name_bytes
    header[64:576] = cmd_main
    header[576:608] = boot_id
    header[608:1632] = cmd_extra
    struct.pack_into("<IQI", header, 1632, rec_dtbo_sz, new_dtbo_off, 1648)

    out_boot.parent.mkdir(parents=True, exist_ok=True)
    with out_boot.open("wb") as f:
        f.write(header)
        f.write(pad(new_kernel, page_size))
        if r_sz:
            f.write(pad(ramdisk, page_size))
        if s_sz:
            f.write(pad(second, page_size))
        if rec_dtbo_sz:
            f.write(pad(rec_dtbo, page_size))

    print(f"[PASS] Repacked {out_boot} ({out_boot.stat().st_size} bytes)")
    print(f"       kernel={len(new_kernel)} B | ramdisk={r_sz} B | page={page_size} | hdr_ver=1")
    print(f"       cmdline={final_cmd.decode('ascii')}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-boot", type=Path, required=True)
    ap.add_argument("--kernel-gz-dtb", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--extra-cmdline", default="androidboot.selinux=permissive printk.devkmsg=on ignore_loglevel")
    args = ap.parse_args()
    repack_v1(args.base_boot, args.kernel_gz_dtb, args.out, args.extra_cmdline)


if __name__ == "__main__":
    main()
