#!/usr/bin/env python3
"""Stage 5B non-destructive Android 17 RAM-only boot.img repacker for PCHM30 on Linux 6.12.

Uses our deterministic static ARM64 first-stage /init (pchm30_first_stage_init) which:
  1. Mounts /system (EROFS RO), /vendor (ext4 RO), /odm (loop RO)
  2. Copies /hal612/* into an exec-enabled tmpfs at /system/debug_ramdisk/hal612
  3. Executes every bind-mount in /hal612/bind_mounts.txt BEFORE second_stage_init starts
  4. Switches root to /system and execs /system/bin/init selinux_setup

User's real /data, /metadata, /cache, /persist, /opporeserve2 partitions are NEVER mounted
or touched — pure RAM tmpfs is used for safe bring-up!
NEVER flashes any partition — strictly for memory-only `fastboot boot`.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import re
import struct
from pathlib import Path


def align_page(n: int, page: int) -> int:
    return ((n + page - 1) // page) * page


def pad_page(b: bytes, page: int) -> bytes:
    rem = len(b) % page
    return b if rem == 0 else b + b"\x00" * (page - rem)


def build_cpio_newc(entries: list[tuple[dict, bytes]]) -> bytes:
    out = bytearray()
    next_ino = 100
    for meta, data in entries:
        name_b = meta["name"].encode("utf-8") + b"\x00"
        ino = next_ino
        next_ino += 1
        mode = meta["mode"]
        uid = meta.get("uid", 0)
        gid = meta.get("gid", 0)
        nlink = meta.get("nlink", 2 if (mode & 0o170000) == 0o040000 else 1)
        hdr = (
            "070701"
            f"{ino:08x}{mode:08x}{uid:08x}{gid:08x}{nlink:08x}{0:08x}"
            f"{len(data):08x}{0:08x}{0:08x}{0:08x}{0:08x}{len(name_b):08x}{0:08x}"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_b)
        while len(out) % 4:
            out.append(0)
        out.extend(data)
        while len(out) % 4:
            out.append(0)
    trailer = b"TRAILER!!!\x00"
    hdr = (
        "070701"
        f"{0:08x}{0:08x}{0:08x}{0:08x}{1:08x}{0:08x}"
        f"{0:08x}{0:08x}{0:08x}{0:08x}{0:08x}{len(trailer):08x}{0:08x}"
    ).encode("ascii")
    out.extend(hdr)
    out.extend(trailer)
    while len(out) % 4:
        out.append(0)
    return bytes(out)


def patch_vendor_manifest(xml_text: str) -> bytes:
    def strip_hal(match: re.Match[str]) -> str:
        block = match.group(0)
        if "android.hardware.keymaster" in block or "android.hardware.gatekeeper" in block:
            return ""
        return block

    patched = re.sub(r"\s*<hal\b[^>]*>.*?</hal>", strip_hal, xml_text, flags=re.S)
    keymint_hals = """
    <hal format="aidl">
        <name>android.hardware.security.keymint</name>
        <version>5</version>
        <interface>
            <name>IKeyMintDevice</name>
            <instance>default</instance>
        </interface>
        <interface>
            <name>IRemotelyProvisionedComponent</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.security.secureclock</name>
        <version>1</version>
        <interface>
            <name>ISecureClock</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.security.sharedsecret</name>
        <version>1</version>
        <interface>
            <name>ISharedSecret</name>
            <instance>default</instance>
        </interface>
    </hal>
"""
    if "</manifest>" not in patched:
        raise SystemExit("[FATAL] </manifest> not found in vendor manifest")
    return patched.replace("</manifest>", keymint_hals + "</manifest>", 1).encode("utf-8")


SAFE_RAM_FSTAB = """\
# PCHM30 Linux 6.12 Stage 5B SAFE RAM-ONLY fstab.qcom
# User's real /data, /metadata, /cache, /persist, /opporeserve2 partitions are NEVER mounted!
# Writable RAM tmpfs mounts are executed directly in keymint.rc (on early-fs / on late-fs)
# so fs_mgr never rejects non-block 'tmpfs' entries.
#<src>                                                 <mnt_point>               <type>  <mnt_flags and options>                                            <fs_mgr_flags>
/dev/block/platform/soc/4804000.ufshc/by-name/modem    /vendor/firmware_mnt      vfat    ro,shortname=lower,uid=0,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait
/dev/block/platform/soc/4804000.ufshc/by-name/dsp      /vendor/dsp               ext4    ro,nosuid,nodev,barrier=1                                          wait
/dev/block/platform/soc/4804000.ufshc/by-name/bluetooth /vendor/bt_firmware      vfat    ro,shortname=lower,uid=1002,gid=3002,dmask=227,fmask=337,context=u:object_r:bt_firmware_file:s0 wait
/dev/block/zram0                                       none                      swap    defaults                                                           zramsize=1073741824
""".encode("utf-8")


KEYMINT_RC = """\
# PCHM30 Linux 6.12 Stage 5B RAM-only KeyMint V5 + USB ADB + diagnostic logger
# Bind-mounted over /system/etc/init/drmserver.rc so it runs in full system init context!
on early-init
    setprop sys.usb.controller 4e00000.dwc3
    start pchm30_pmsg_logger

on init
    start keymaster-4-0

# Wait for init.qcom.usb.rc to mount /dev/usb-ffs/adb and set sys.usb.configfs=1
on property:sys.usb.configfs=1
    setprop sys.usb.controller 4e00000.dwc3
    setprop persist.sys.usb.config adb
    setprop sys.usb.config adb

service pchm30_pmsg_logger /system/bin/sh /debug_ramdisk/hal612/dump_to_pmsg.sh
    user root
    group root
    seclabel u:r:init:s0
    stdio_to_kmsg
    oneshot

service keymaster-4-0 /system/bin/drmserver
    class early_hal
    user root
    group system drmrpc
    seclabel u:r:init:s0
    stdio_to_kmsg
""".encode("utf-8")


DUMP_TO_PMSG_SH = """\
#!/system/bin/sh
# Captures live service failures and system state into kmsg + /dev/pmsg0
sleep 8
echo "=== PCHM30_DIAG_T8 ==="
ls -la /dev/*binder* /dev/binderfs/ /debug_ramdisk/hal612/ 2>&1
service list 2>&1 | grep -iE "keymint|secureclock|sharedsecret|keystore|vold" | head -n 20
echo "=== PROBE LOGD / VOLD / VNDSERVICEMANAGER STDERR ==="
if ! ps -A | grep -q " logd$"; then
    echo "--- logd stderr ---"
    /system/bin/logd 2>&1 | head -n 5 &
    sleep 1
fi
if ! ps -A | grep -q " vold$"; then
    echo "--- vold stderr ---"
    /system/bin/vold --blkid_context=u:r:blkid:s0 --blkid_untrusted_context=u:r:blkid_untrusted:s0 --fsck_context=u:r:fsck:s0 --fsck_untrusted_context=u:r:fsck_untrusted:s0 2>&1 | head -n 8 &
    sleep 1
fi
if ! ps -A | grep -q " vndservicemanager$"; then
    echo "--- vndservicemanager stderr ---"
    /vendor/bin/vndservicemanager /dev/vndbinder 2>&1 | head -n 5 &
    sleep 1
fi
sleep 12
echo "=== PCHM30_DIAG_T22 ==="
getprop | grep -E "init\\.svc\\.(keymaster|keystore|vold|logd|adbd|zygote|surfaceflinger)|apexd\\.status|sys\\.usb" | head -n 30
ps -A | grep -E "keymint|keystore|vold|logd|adbd|zygote|surfaceflinger|servicemanager" | head -n 25
""".encode("utf-8")


EMPTY_RC = b"# Disabled on Linux 6.12 Stage 5B (legacy 4.14 QSEECOM/display blob)\n"


RMTFS_RC = """\
# PCHM30 Linux 6.12 Stage 5B safe RAM-only rmtfs + tqftpserv + WCN3990/DSP starter
service vendor.rmt_storage /system/bin/sh /debug_ramdisk/hal612/start_qcom_daemons.sh
    class core
    user root
    group root system
    oneshot
""".encode("utf-8")


START_QCOM_DAEMONS_SH = """\
#!/system/bin/sh
BYNAME=/dev/block/platform/soc/4804000.ufshc/by-name
mkdir -p /dev/rmtfs_ro /dev/fw612/ath10k/WCN3990/hw1.0 /dev/fw612/qcom /dev/fw612/tp/19021 /var/lib/tqftpserv 2>/dev/null

dd if="$BYNAME/modemst1" of=/dev/rmtfs_ro/modemst1 bs=1M 2>/dev/null
dd if="$BYNAME/modemst2" of=/dev/rmtfs_ro/modemst2 bs=1M 2>/dev/null
dd if="$BYNAME/fsg"      of=/dev/rmtfs_ro/fsg      bs=1M 2>/dev/null
dd if="$BYNAME/fsc"      of=/dev/rmtfs_ro/fsc      bs=1M 2>/dev/null

for f in /vendor/firmware_mnt/image/*; do
    bn=$(basename "$f")
    [ -e "/dev/fw612/$bn" ] || ln -s "$f" "/dev/fw612/$bn"
done
for f in /vendor/firmware/*; do
    bn=$(basename "$f")
    [ -e "/dev/fw612/qcom/$bn" ] || ln -s "$f" "/dev/fw612/qcom/$bn"
    [ -e "/dev/fw612/$bn" ] || ln -s "$f" "/dev/fw612/$bn"
done
if [ -f /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin ]; then
    ln -sf /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin /dev/fw612/tp/19021/FW_NF_NT36525B_BOE.bin
fi
cp /debug_ramdisk/hal612/firmware-5.bin /dev/fw612/ath10k/WCN3990/hw1.0/firmware-5.bin
cp /debug_ramdisk/hal612/board-2.bin    /dev/fw612/ath10k/WCN3990/hw1.0/board-2.bin
ln -sf /vendor/firmware_mnt/image/bdwlan.bin /dev/fw612/ath10k/WCN3990/hw1.0/board.bin

echo /dev/fw612 > /sys/module/firmware_class/parameters/path 2>/dev/null

LD_LIBRARY_PATH=/vendor/lib64 /vendor/bin/pd-mapper </dev/null >/dev/pd-mapper.log 2>&1 &
/debug_ramdisk/hal612/tqftpserv </dev/null >/dev/tqftpserv.log 2>&1 &
/debug_ramdisk/hal612/rmtfs -r -P -o /dev/rmtfs_ro </dev/null >/dev/rmtfs.log 2>&1 &
sleep 2

for r in /sys/class/remoteproc/remoteproc*; do
    st=$(cat "$r/state" 2>/dev/null)
    if [ "$st" = "offline" ]; then
        echo start > "$r/state" 2>/dev/null
    fi
done
""".encode("utf-8")


BIND_MOUNTS_TXT = """\
# Applied by pchm30_first_stage_init BEFORE /system/bin/init selinux_setup starts
# Note: /system is SAR rootfs, so /system/bin/* lives at /system/system/bin/* pre-switch_root!
/system/debug_ramdisk/hal612/fstab.qcom          /system/system_ext/etc/pchm30/fstab.qcom
/system/debug_ramdisk/hal612/fstab.qcom          /system/vendor/etc/fstab.qcom
/system/debug_ramdisk/hal612/vendor_manifest.xml /system/vendor/etc/vintf/manifest.xml
/system/debug_ramdisk/hal612/pchm30_soft_keymint /system/system/bin/drmserver
/system/debug_ramdisk/hal612/keymint.rc          /system/system/etc/init/drmserver.rc
/system/debug_ramdisk/hal612/empty.rc            /system/vendor/etc/init/android.hardware.keymaster@4.0-service-qti.rc
/system/debug_ramdisk/hal612/empty.rc            /system/vendor/etc/init/android.hardware.gatekeeper@1.0-service-qti.rc
/system/debug_ramdisk/hal612/rmtfs.rc            /system/vendor/etc/init/vendor.qti.rmt_storage.rc
""".encode("utf-8")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-boot", type=Path, required=True)
    ap.add_argument("--kernel-gz-dtb", type=Path, required=True)
    ap.add_argument("--first-stage-init", type=Path, required=True)
    ap.add_argument("--soft-keymint", type=Path, required=True)
    ap.add_argument("--stage5-tools-dir", type=Path, required=True)
    ap.add_argument("--wcn3990-fw-dir", type=Path, required=True)
    ap.add_argument("--vendor-manifest", type=Path, required=True)
    ap.add_argument("--adbkey-pub", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument(
        "--extra-cmdline",
        default="androidboot.selinux=permissive printk.devkmsg=on ignore_loglevel pchm30_stage2_watchdog.auto_reboot_sec=180",
    )
    args = ap.parse_args()

    raw = args.base_boot.read_bytes()
    if raw[:8] != b"ANDROID!":
        raise SystemExit(f"[FATAL] Not an Android boot.img: {args.base_boot}")
    (k_sz, k_addr, r_sz, r_addr, s_sz, s_addr, tags_addr, page_size, hdr_ver, os_ver) = struct.unpack_from("<10I", raw, 8)
    if hdr_ver != 1:
        raise SystemExit(f"[FATAL] Expected hdr_ver=1, got {hdr_ver}")

    name_bytes = raw[48:64]
    base_cmd = (raw[64:576].split(b"\x00", 1)[0] + raw[608:1632].split(b"\x00", 1)[0]).decode("ascii", "replace").strip()
    rec_dtbo_sz, _, _ = struct.unpack_from("<IQI", raw, 1632)

    k_off = page_size
    r_off = k_off + align_page(k_sz, page_size)
    s_off = r_off + align_page(r_sz, page_size)
    dtbo_off = s_off + align_page(s_sz, page_size)
    second = raw[s_off : s_off + s_sz]
    rec_dtbo = raw[dtbo_off : dtbo_off + rec_dtbo_sz]

    entries: list[tuple[dict, bytes]] = []
    def add_dir(path: str, mode: int = 0o040755) -> None:
        entries.append(({"name": path, "mode": mode, "nlink": 2}, b""))

    def add_file(path: str, content: bytes, mode: int = 0o100644) -> None:
        entries.append(({"name": path, "mode": mode, "nlink": 1}, content))

    for d in ("dev", "proc", "sys", "mnt", "system", "hal612"):
        add_dir(d, 0o040755)

    add_file("init", args.first_stage_init.read_bytes(), 0o100755)
    add_file("hal612/pchm30_soft_keymint", args.soft_keymint.read_bytes(), 0o100755)
    add_file("hal612/rmtfs", (args.stage5_tools_dir / "rmtfs").read_bytes(), 0o100755)
    add_file("hal612/tqftpserv", (args.stage5_tools_dir / "tqftpserv").read_bytes(), 0o100755)
    add_file("hal612/qrtr-lookup", (args.stage5_tools_dir / "qrtr-lookup").read_bytes(), 0o100755)
    add_file("hal612/firmware-5.bin", (args.wcn3990_fw_dir / "firmware-5.bin").read_bytes(), 0o100644)
    add_file("hal612/board-2.bin", (args.wcn3990_fw_dir / "board-2.bin").read_bytes(), 0o100644)
    add_file("hal612/fstab.qcom", SAFE_RAM_FSTAB, 0o100644)
    add_file("hal612/vendor_manifest.xml", patch_vendor_manifest(args.vendor_manifest.read_text("utf-8")), 0o100644)
    add_file("hal612/keymint.rc", KEYMINT_RC, 0o100644)
    add_file("hal612/empty.rc", EMPTY_RC, 0o100644)
    add_file("hal612/rmtfs.rc", RMTFS_RC, 0o100644)
    add_file("hal612/start_qcom_daemons.sh", START_QCOM_DAEMONS_SH, 0o100755)
    add_file("hal612/dump_to_pmsg.sh", DUMP_TO_PMSG_SH, 0o100755)
    add_file("hal612/adb_keys", args.adbkey_pub.read_bytes(), 0o100644)
    add_file("hal612/bind_mounts.txt", BIND_MOUNTS_TXT, 0o100644)

    new_ramdisk = gzip.compress(build_cpio_newc(entries), compresslevel=6)
    new_kernel = args.kernel_gz_dtb.read_bytes()

    cmd_parts = [p for p in base_cmd.split() if not p.startswith("androidboot.selinux=")]
    for tok in args.extra_cmdline.split():
        if tok not in cmd_parts:
            cmd_parts.append(tok)
    final_cmd = " ".join(cmd_parts).encode("ascii")
    cmd_main = final_cmd[:511].ljust(512, b"\x00")
    cmd_extra = final_cmd[511:].ljust(1024, b"\x00")

    sha = hashlib.sha1()
    for blob, sz in ((new_kernel, len(new_kernel)), (new_ramdisk, len(new_ramdisk)), (second, s_sz)):
        sha.update(blob)
        sha.update(struct.pack("<I", sz))
    if rec_dtbo_sz > 0:
        sha.update(rec_dtbo)
        sha.update(struct.pack("<I", rec_dtbo_sz))
    boot_id = sha.digest().ljust(32, b"\x00")

    new_dtbo_off = (
        page_size + align_page(len(new_kernel), page_size) + align_page(len(new_ramdisk), page_size) + align_page(s_sz, page_size)
        if rec_dtbo_sz
        else 0
    )

    header = bytearray(page_size)
    header[0:8] = b"ANDROID!"
    struct.pack_into(
        "<10I",
        header,
        8,
        len(new_kernel),
        k_addr,
        len(new_ramdisk),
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

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("wb") as f:
        f.write(header)
        f.write(pad_page(new_kernel, page_size))
        f.write(pad_page(new_ramdisk, page_size))
        if s_sz:
            f.write(pad_page(second, page_size))
        if rec_dtbo_sz:
            f.write(pad_page(rec_dtbo, page_size))

    print(f"[PASS] Packed Stage 5B v2 RAM-only Android 17 boot image: {args.out} ({args.out.stat().st_size} bytes)")
    print(f"       kernel={len(new_kernel)} B | ramdisk={len(new_ramdisk)} B | entries={len(entries)}")


if __name__ == "__main__":
    main()
