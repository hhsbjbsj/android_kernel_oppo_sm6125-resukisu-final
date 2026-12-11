#!/usr/bin/env python3
"""Build Recovery-flashable AnyKernel3 ZIP (PCHM30 Linux 6.12.121 + KernelSU LKM v48-daily)
and companion 1-click Stock 4.14 Boot Restore ZIP.
"""
from __future__ import annotations

import hashlib
import os
import zipfile
from pathlib import Path

REPO = Path(r"D:\pchm30-gki-6.12")
AK3_SRC = REPO / "out/AnyKernel3"
KERNEL_GZ_DTB = REPO / "out/stage2_ci_v47/Image.gz-stockdtb"
RAMDISK_DAILY = REPO / "out/ak3_staging/ramdisk-v48-daily.cpio.gz"
STOCK_BOOT = REPO / "backups/stock-run152-boot.img"

OUT_AK3_ZIP = REPO / "out/PCHM30-GKI-6.12.121-KernelSU-LKM-v48-daily-AK3.zip"
OUT_RESTORE_ZIP = REPO / "out/PCHM30-Restore-Stock-4.14-Boot.zip"

ANYKERNEL_SH = """\
### AnyKernel3 Ramdisk Mod Script
## OPPO A11x (PCHM30 / 19021 / SM6125) - Mainline Linux 6.12.121 GKI + KernelSU LKM (v48-daily)

### AnyKernel setup
properties() { '
kernel.string=PCHM30 Mainline Linux 6.12.121 GKI + KernelSU LKM (v48-daily)
do.devicecheck=0
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties

### AnyKernel install
BLOCK=auto;
IS_SLOT_DEVICE=0;
RAMDISK_COMPRESSION=none;
PATCH_VBMETA_FLAG=auto;
NO_MAGISK_CHECK=1;

# import functions/variables and setup patching
. tools/ak3-core.sh;

# Auto-backup original 4.14 boot once before first flash (never overwrites existing backup!)
BACKUP_DIR=/sdcard/PCHM30_Backup;
if [ -d /sdcard ] && [ ! -f "$BACKUP_DIR/stock-4.14-boot.img" ] && [ -e "$BLOCK" ]; then
  mkdir -p "$BACKUP_DIR";
  ui_print " - Backing up current boot -> $BACKUP_DIR/stock-4.14-boot.img";
  dd if="$BLOCK" of="$BACKUP_DIR/stock-4.14-boot.img" bs=1048576 2>/dev/null || dd if="$BLOCK" of="$BACKUP_DIR/stock-4.14-boot.img" bs=4096 2>/dev/null;
fi;

ui_print " - Unpacking boot partition ($BLOCK)...";
split_boot;

ui_print " - Patching cmdline for Linux 6.12.121 + KernelSU LKM...";
patch_cmdline "skip_initramfs" "";
patch_cmdline "androidboot.selinux=" "androidboot.selinux=permissive";
patch_cmdline "audit=" "audit=0";
patch_cmdline "printk.devkmsg=" "printk.devkmsg=on";
patch_cmdline "pchm30_stage2_watchdog.auto_reboot_sec=" "pchm30_stage2_watchdog.auto_reboot_sec=0";

ui_print " - Installing Linux 6.12.121 Image.gz-dtb + 6.12 daily ramdisk (ksuinit + kernelsu.ko + HAL612)...";
flash_boot;
ui_print " - Done! Linux 6.12.121 + KernelSU LKM (v48-daily) installed.";
"""

RESTORE_UPDATER_SCRIPT = "#Dummy file; update-binary is a shell script.\n"

def make_restore_update_binary(expected_sha256: str) -> bytes:
    script = f"""\
#!/sbin/sh
OUTFD=$2
ZIPFILE=$3

ui_print() {{
  echo -e "ui_print $1\\nui_print" >> /proc/self/fd/$OUTFD
}}

ui_print "=============================================="
ui_print " PCHM30 Stock 4.14 Boot Partition Restore"
ui_print "=============================================="

TMPDIR=/tmp/pchm30_restore
rm -rf "$TMPDIR"
mkdir -p "$TMPDIR"
unzip -o "$ZIPFILE" "stock-4.14-boot.img" -d "$TMPDIR" >/dev/null 2>&1 || {{
  ui_print "! Failed to extract stock-4.14-boot.img"
  exit 1
}}

IMG="$TMPDIR/stock-4.14-boot.img"
GOT=$(sha256sum "$IMG" | awk '{{print $1}}')
EXP="{expected_sha256}"
if [ "$GOT" != "$EXP" ]; then
  ui_print "! SHA256 mismatch: $GOT != $EXP"
  exit 1
fi
ui_print " - Verified stock 4.14 boot SHA256 OK"

BLK=""
for p in \\
  /dev/block/bootdevice/by-name/boot \\
  /dev/block/platform/soc/4804000.ufshc/by-name/boot \\
  /dev/block/by-name/boot; do
  if [ -e "$p" ]; then
    BLK="$p"
    break
  fi
done

if [ -z "$BLK" ]; then
  ui_print "! Could not locate boot block device!"
  exit 1
fi

ui_print " - Flashing stock 4.14 boot -> $BLK"
dd if="$IMG" of="$BLK" bs=1048576 2>/dev/null || dd if="$IMG" of="$BLK" bs=4096 || {{
  ui_print "! dd write failed!"
  exit 1
}}
if [ -f /data/system/locksettings.db.stock414 ]; then
  ui_print " - Restoring stock 4.14 locksettings.db"
  cp -pf /data/system/locksettings.db.stock414 /data/system/locksettings.db 2>/dev/null
  rm -f /data/system/locksettings.db-journal /data/system/locksettings.db-wal /data/system/locksettings.db-shm 2>/dev/null
fi
sync
rm -rf "$TMPDIR"
ui_print " - Stock 4.14 boot restored successfully!"
exit 0
"""
    return script.encode("utf-8")


def write_zip_file(zf: zipfile.ZipFile, arcname: str, data: bytes, executable: bool = False) -> None:
    zi = zipfile.ZipInfo(arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = ((0o100755 if executable else 0o100644) << 16)
    zf.writestr(zi, data)


def build_ak3_zip() -> None:
    assert AK3_SRC.is_dir(), f"Missing {AK3_SRC}"
    assert KERNEL_GZ_DTB.is_file(), f"Missing {KERNEL_GZ_DTB}"
    assert RAMDISK_DAILY.is_file(), f"Missing {RAMDISK_DAILY}"

    with zipfile.ZipFile(OUT_AK3_ZIP, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        # Include META-INF/ and tools/ from official osm0sis AnyKernel3 (convert text scripts to LF!)
        for sub in ("META-INF", "tools"):
            base = AK3_SRC / sub
            for root, _, files in os.walk(base):
                for fn in sorted(files):
                    p = Path(root) / fn
                    rel = p.relative_to(AK3_SRC).as_posix()
                    data = p.read_bytes()
                    is_text_script = fn.endswith(".sh") or fn in ("update-binary", "updater-script")
                    if is_text_script and b"\x00" not in data[:256]:
                        data = data.replace(b"\r\n", b"\n")
                    is_exec = is_text_script or (sub == "tools" and not fn.endswith(".sh"))
                    write_zip_file(zf, rel, data, executable=is_exec)

        # Write our LF-clean anykernel.sh + Image.gz-dtb + ramdisk-new.cpio.gz
        write_zip_file(zf, "anykernel.sh", ANYKERNEL_SH.encode("utf-8"), executable=True)
        write_zip_file(zf, "Image.gz-dtb", KERNEL_GZ_DTB.read_bytes(), executable=False)
        write_zip_file(zf, "ramdisk-new.cpio.gz", RAMDISK_DAILY.read_bytes(), executable=False)

    print(f"[OK] Built AK3 ZIP: {OUT_AK3_ZIP} ({OUT_AK3_ZIP.stat().st_size:,} B)")


def build_restore_zip() -> None:
    assert STOCK_BOOT.is_file(), f"Missing {STOCK_BOOT}"
    boot_bytes = STOCK_BOOT.read_bytes()
    sha = hashlib.sha256(boot_bytes).hexdigest()
    with zipfile.ZipFile(OUT_RESTORE_ZIP, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        write_zip_file(zf, "META-INF/com/google/android/update-binary", make_restore_update_binary(sha), executable=True)
        write_zip_file(zf, "META-INF/com/google/android/updater-script", RESTORE_UPDATER_SCRIPT.encode("utf-8"), executable=False)
        write_zip_file(zf, "stock-4.14-boot.img", boot_bytes, executable=False)
    print(f"[OK] Built 4.14 Restore ZIP: {OUT_RESTORE_ZIP} ({OUT_RESTORE_ZIP.stat().st_size:,} B, boot sha256={sha})")


if __name__ == "__main__":
    build_ak3_zip()
    build_restore_zip()
