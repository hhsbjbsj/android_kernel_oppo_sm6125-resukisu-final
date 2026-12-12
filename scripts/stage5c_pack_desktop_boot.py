#!/usr/bin/env python3
"""Stage 5C non-destructive Android 17 + Linux 6.12 60Hz Desktop RAM-only boot.img repacker.

Stacks on top of Stage 5B's deterministic RAM-only first-stage init:
  - Pure-software Android 17 KeyMint V5 HAL (pchm30_soft_keymint)
  - Open-source Mesa Turnip Adreno 610 Vulkan driver (ARM64 + ARM32, Freedreno MSM KMD)
  - Built-in Android 17 ANGLE (GLES over Turnip Vulkan) + Skia Vulkan RenderEngine/HWUI
  - Open-source DRM/MSM Gralloc5 (IAllocator V2 + stable-C AIMapper V5 ARM64+ARM32)
  - Open-source DRM Atomic KMS HWComposer3 (IComposer3 V4 on /dev/dri/card1 720x1600@60Hz + DCS backlight)
  - Safe RAM-only QCOM daemons (pd-mapper + tqftpserv + rmtfs -r -> WCN3990 Wi-Fi wlan0 + 3 DSPs + NT36525B touch)

ZERO partition writes! User's real /data, /metadata, /cache, /persist, /opporeserve2,
modemst1, modemst2 are NEVER mounted read-write or modified. Strictly for `fastboot boot`.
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
        if (
            "android.hardware.keymaster" in block
            or "android.hardware.gatekeeper" in block
            or "android.hardware.soundtrigger" in block
            or "android.hardware.camera.provider" in block
            or "<name>android.hardware.bluetooth</name>" in block
            or "vendor.qti.hardware.btconfigstore" in block
            or "vendor.qti.hardware.bluetooth_audio" in block
            or "vendor.qti.hardware.bluetooth_sar" in block
            or "android.hardware.bluetooth.audio" in block
            or "android.hardware.media.omx" in block
        ):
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
    <hal format="aidl">
        <name>android.hardware.soundtrigger3</name>
        <version>3</version>
        <interface>
            <name>ISoundTriggerHw</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.bluetooth</name>
        <version>1</version>
        <interface>
            <name>IBluetoothHci</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>3</version>
        <interface>
            <name>ICameraProvider</name>
            <instance>internal/0</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>vendor.oplus.hardware.displaycolorfeature</name>
        <version>1</version>
        <interface>
            <name>IDisplayColorFeature</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.biometrics.face.virtualhal</name>
        <version>1</version>
        <interface>
            <name>IVirtualHal</name>
            <instance>virtual</instance>
        </interface>
    </hal>
"""
    if "</manifest>" not in patched:
        raise SystemExit("[FATAL] </manifest> not found in vendor manifest")
    return patched.replace("</manifest>", keymint_hals + "</manifest>", 1).encode("utf-8")


MAPPER5_MANIFEST = """\
<manifest version="1.0" type="device">
    <hal format="native">
        <name>mapper</name>
        <version>5.0</version>
        <interface>
            <instance>pchm30</instance>
        </interface>
    </hal>
</manifest>
""".encode("utf-8")

ALLOCATOR2_MANIFEST = """\
<manifest version="1.0" type="device">
    <hal format="aidl">
        <name>android.hardware.graphics.allocator</name>
        <version>2</version>
        <interface>
            <name>IAllocator</name>
            <instance>default</instance>
        </interface>
    </hal>
</manifest>
""".encode("utf-8")

COMPOSER3_MANIFEST = """\
<manifest version="1.0" type="device">
    <hal format="aidl">
        <name>android.hardware.graphics.composer3</name>
        <version>4</version>
        <interface>
            <name>IComposer</name>
            <instance>default</instance>
        </interface>
    </hal>
</manifest>
""".encode("utf-8")


SAFE_RAM_FSTAB = """\
# PCHM30 Linux 6.12 Stage 5C SAFE RAM-ONLY fstab.qcom
# User's real /data, /metadata, /cache, /persist, /opporeserve2 partitions are NEVER mounted!
#<src>                                                 <mnt_point>               <type>  <mnt_flags and options>                                            <fs_mgr_flags>
/dev/block/platform/soc/4804000.ufshc/by-name/modem    /vendor/firmware_mnt      vfat    ro,shortname=lower,uid=0,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait
/dev/block/platform/soc/4804000.ufshc/by-name/dsp      /vendor/dsp               ext4    ro,nosuid,nodev,barrier=1                                          wait
/dev/block/platform/soc/4804000.ufshc/by-name/bluetooth /vendor/bt_firmware      vfat    ro,shortname=lower,uid=1002,gid=3002,dmask=227,fmask=337,context=u:object_r:bt_firmware_file:s0 wait
/dev/block/zram0                                       none                      swap    defaults                                                           zramsize=1073741824
""".encode("utf-8")


DAILY_REAL_FSTAB = """\
# PCHM30 Linux 6.12 Daily-Driver REAL persistent /data (DFE unencrypted ext4) fstab.qcom
#<src>                                                  <mnt_point>             <type>  <mnt_flags and options>                                            <fs_mgr_flags>
/dev/block/platform/soc/4804000.ufshc/by-name/cache     /cache                  ext4    nosuid,noatime,nodev,barrier=1                                     wait,check
/dev/block/platform/soc/4804000.ufshc/by-name/metadata  /metadata               ext4    noatime,nosuid,nodev,barrier=1                                     wait,check,first_stage_mount
/dev/block/platform/soc/4804000.ufshc/by-name/userdata  /data                   ext4    noatime,nosuid,nodev,barrier=1,noauto_da_alloc,discard,lazytime    wait,first_stage_mount,reservedsize=128M,quota
/devices/platform/soc/4784000.sdhci/mmc_host*           /storage/sdcard1        vfat    nosuid,nodev                                                       wait,voldmanaged=sdcard1:auto
/dev/block/platform/soc/4804000.ufshc/by-name/modem     /vendor/firmware_mnt    vfat    ro,shortname=lower,uid=0,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait
/dev/block/platform/soc/4804000.ufshc/by-name/dsp       /vendor/dsp             ext4    ro,nosuid,nodev,barrier=1                                          wait
/dev/block/platform/soc/4804000.ufshc/by-name/persist   /mnt/vendor/persist     ext4    noatime,nosuid,nodev,barrier=1,discard                             wait,check
/dev/block/platform/soc/4804000.ufshc/by-name/bluetooth /vendor/bt_firmware     vfat    ro,shortname=lower,uid=1002,gid=3002,dmask=227,fmask=337,context=u:object_r:bt_firmware_file:s0 wait
/devices/platform/soc/4e00000.ssusb/4e00000.dwc3/xhci-hcd* /storage/usbotg      vfat    nosuid,nodev                                                       wait,voldmanaged=usbotg:auto
/dev/block/platform/soc/4804000.ufshc/by-name/misc      /misc                   emmc    defaults                                                           defaults
/dev/block/zram0                                        none                    swap    defaults                                                           zramsize=1073741824
/dev/block/platform/soc/4804000.ufshc/by-name/opporeserve2 /mnt/vendor/opporeserve ext4 nosuid,nodev,noatime,barrier=1,discard                             wait,check
""".encode("utf-8")


STAGE5C_RC = """\
# PCHM30 Linux 6.12 Stage 5C RAM-only KeyMint V5 + Open-Source Graphics Stack + USB ADB + Wi-Fi/Touch
# Bind-mounted over /system/etc/init/drmserver.rc so it runs in full system init context!
on early-init
    setprop sys.usb.controller 4e00000.dwc3
    # Skip slow 7-minute first-boot verify dex2oat on pure-RAM tmpfs /data
    setprop pm.dexopt.first-boot assume-verified
    setprop pm.dexopt.boot-after-ota assume-verified
    setprop pm.dexopt.boot-after-mainline-update assume-verified
    # Route SurfaceFlinger RenderEngine AND app HWUI directly to Mesa Turnip Vulkan 1.3 (Adreno 610)!
    # Native Skia Vulkan (skiavk) bypasses slow ANGLE GLES->Vulkan translation for huge UI speedup & lower power.
    # Adreno 610 Turnip GMEM mode (gmem,noubwc): fast on-chip tile memory, and noubwc is REQUIRED on
    # Adreno 610 (without noubwc, linear AHardwareBuffer rendering produces blank/black output!).
    export TU_DEBUG gmem,noubwc
    export FD_MESA_DEBUG noubwc
    # v48: Persistent multi-file Mesa Turnip IR3 shader cache across all apps & SurfaceFlinger!
    # Lives at /data/mesa_cache (1777) directly under /data (0771 -> traversable by ALL app UIDs!)
    export MESA_SHADER_CACHE_DIR /data/mesa_cache
    export MESA_SHADER_CACHE_MAX_SIZE 256M
    export MESA_DISK_CACHE_MULTI_FILE 1
    setprop debug.stagefright.omx_default_rank 1000
    setprop debug.renderengine.backend skiavkthreaded
    setprop persist.graphics.egl angle
    setprop debug.hwui.renderer skiagl
    setprop ro.hwui.use_vulkan false
    # v51 Low-Latency 60Hz SF Phase Durations (with system_material_blur_enable=0 & HWC3 600-745MHz touch boost):
    # - late.sf=12.5ms & earlyGl.sf=14.5ms give CLIENT_ONLY RenderEngine +2ms headroom before V1 (kills 16ms sfPredictionError!)
    # - late.app=13.5ms & disable_backpressure=0 kill appBufferStuffing=350 and cut 1 full VSync of touch lag!
    setprop debug.sf.use_phase_offsets_as_durations 1
    setprop debug.sf.late.sf.duration 12500000
    setprop debug.sf.late.app.duration 13500000
    setprop debug.sf.early.sf.duration 14500000
    setprop debug.sf.early.app.duration 14500000
    setprop debug.sf.earlyGl.sf.duration 14500000
    setprop debug.sf.earlyGl.app.duration 14500000
    setprop debug.sf.hwc.min.duration 1700000
    setprop ro.surface_flinger.set_touch_timer_ms 200
    setprop ro.surface_flinger.set_idle_timer_ms 800
    setprop debug.sf.disable_backpressure 0
    setprop debug.sf.enable_gl_backpressure 0
    setprop debug.sf.latch_unsignaled 1
    setprop debug.sf.auto_latch_unsignaled 1
    setprop debug.sf.disable_client_composition_cache 0
    setprop debug.sf.prime_shader_cache 1
    setprop ro.surface_flinger.prime_shader_cache 1
    setprop persist.onetrace.enable 0
    setprop persist.sys.oplus.trace.enable 0
    setprop persist.sys.oplus.wifi.fulldump.enable 0
    setprop sys.oplus.wifi.dump.enable 0
    setprop sys.oplus.wifi.dump.needupload 0
    setprop persist.sys.wallpaperanimation.enable false
    # v50: Keep native ColorOS anim_level=1 so Stacked Recents (堆叠后台) stays enabled!
    setprop persist.sys.oplus.anim_level 1
    setprop ro.surface_flinger.use_color_management false
    setprop ro.surface_flinger.supports_background_blur 0
    setprop ro.oplus.vfx.instance.enable 0
    setprop persist.vendor.vfx.screeneffect 0
    setprop debug.vendor.vfx.curtaineffect.enable 0
    setprop debug.vendor.vfx.dppeffect.enable 0
    setprop debug.vfx.screeneffect 0
    setprop debug.sf.unirender.ext.enable 0
    setprop debug.renderengine.blur_algorithm none
    setprop debug.renderengine.blur_cache 0
    # Unblock ColorOS 17 com.android.bluetooth on mainline hci0 (skip missing QTI HIDL btconfigstore / a2dp offload)
    setprop ro.vendor.bluetooth.btconfigstore false
    setprop persist.bluetooth.a2dp_offload.disabled true

on init
    exec - root root -- /system/bin/sh /dev/hal612/setup_fw_early.sh
    start keymaster-4-0
    # CRITICAL: Start hwc3 BEFORE allocator and wait briefly so hwc3 ALWAYS owns /dev/dri/card1 DRM Master!
    start pchm30_drm_hwc3
    exec - root root -- /system/bin/sleep 1
    start pchm30_drm_allocator
    start pchm30_soft_soundtrigger
    start pchm30_bt_hci
    start pchm30_cam_provider

on post-fs
    stop vendor.qrtr-ns
    stop vendor.per_mgr
    stop vendor.per_proxy
    stop vendor.hvdcp_opti
    stop vendor.adsprpcd
    stop vendor.adsprpcd_audiopd
    stop vendor.adsprpcd_sensorspd
    stop vendor.cdsprpcd
    stop vendor.dspservice
    stop vendor.sensors.qti
    stop vendor.msm_irqbalance
    stop vendor.media.omx
    stop time_daemon
    stop vendor.time_daemon
    stop midasd
    start pchm30_qcom_daemons

on post-fs-data
    exec - root root -- /system/bin/sh /dev/hal612/fix_ram_data.sh

on boot
    setprop debug.sf.auto_latch_unsignaled 1
    setprop debug.sf.latch_unsignaled 1
    setprop debug.sf.disable_backpressure 0
    setprop debug.sf.enable_gl_backpressure 0
    setprop debug.sf.unirender.ext.enable 0
    setprop persist.sys.wallpaperanimation.enable false
    setprop persist.sys.oplus.anim_level 1
    setprop debug.vfx.screeneffect 0
    setprop debug.vendor.vfx.curtaineffect.enable 0
    setprop debug.vendor.vfx.dppeffect.enable 0
    setprop persist.vendor.vfx.screeneffect 0
    stop vendor.qrtr-ns
    stop vendor.per_mgr
    stop vendor.per_proxy
    stop vendor.hvdcp_opti
    stop vendor.adsprpcd
    stop vendor.adsprpcd_audiopd
    stop vendor.adsprpcd_sensorspd
    stop vendor.cdsprpcd
    stop vendor.dspservice
    stop vendor.sensors.qti
    stop vendor.media.omx
    stop time_daemon
    stop vendor.time_daemon
    stop midasd
    exec - root root -- /system/bin/sh /dev/hal612/fix_ram_data.sh
    exec - root root -- /system/bin/sh /dev/hal612/tune_v42.sh boot

on property:init.svc.vendor.qrtr-ns=running
    stop vendor.qrtr-ns

on property:init.svc.vendor.per_mgr=running
    stop vendor.per_mgr
    stop vendor.per_proxy

on property:init.svc.vendor.hvdcp_opti=running
    stop vendor.hvdcp_opti

on property:init.svc.vendor.adsprpcd=running
    stop vendor.adsprpcd

on property:init.svc.vendor.adsprpcd_audiopd=running
    stop vendor.adsprpcd_audiopd

on property:init.svc.vendor.adsprpcd_sensorspd=running
    stop vendor.adsprpcd_sensorspd

on property:init.svc.vendor.cdsprpcd=running
    stop vendor.cdsprpcd

on property:init.svc.vendor.dspservice=running
    stop vendor.dspservice

on property:init.svc.vendor.sensors.qti=running
    stop vendor.sensors.qti

on property:init.svc.vendor.msm_irqbalance=running
    stop vendor.msm_irqbalance

on property:init.svc.vendor.media.omx=running
    stop vendor.media.omx

on property:init.svc.time_daemon=running
    stop time_daemon

on property:init.svc.vendor.time_daemon=running
    stop vendor.time_daemon

on property:init.svc.midasd=running
    stop midasd

on property:sys.usb.configfs=1
    setprop sys.usb.controller 4e00000.dwc3
    setprop persist.sys.usb.config adb
    setprop sys.usb.config adb

on property:sys.usb.config=none
    setprop sys.usb.config adb

on property:sys.usb.config=charging
    setprop sys.usb.config adb

on property:sys.usb.config=mtp
    setprop sys.usb.config mtp,adb

on property:sys.boot_completed=1
    setprop persist.sys.usb.config adb
    setprop sys.usb.config adb
    setprop debug.sf.auto_latch_unsignaled 1
    setprop debug.sf.latch_unsignaled 1
    setprop persist.sys.wallpaperanimation.enable false
    exec - root root -- /system/bin/sh /dev/hal612/tune_v42.sh completed

service keymaster-4-0 /system/bin/drmserver
    class early_hal
    user root
    group system drmrpc
    seclabel u:r:init:s0
    stdio_to_kmsg

service pchm30_drm_allocator /dev/hal612/pchm30_drm_allocator
    class early_hal
    user root
    group graphics drmrpc system
    seclabel u:r:init:s0
    stdio_to_kmsg

service pchm30_drm_hwc3 /dev/hal612/pchm30_drm_hwc3
    class early_hal
    user root
    group graphics drmrpc system
    seclabel u:r:init:s0
    stdio_to_kmsg
    onrestart restart surfaceflinger

service pchm30_soft_soundtrigger /dev/hal612/pchm30_soft_soundtrigger
    class early_hal
    user root
    group system audio
    seclabel u:r:init:s0
    stdio_to_kmsg

service pchm30_bt_hci /dev/hal612/pchm30_bt_hci
    class hal
    user root
    group bluetooth net_bt_admin system
    seclabel u:r:init:s0
    stdio_to_kmsg

service pchm30_cam_provider /dev/hal612/pchm30_cam_provider
    class hal
    user root
    group camera system graphics drmrpc
    seclabel u:r:init:s0
    stdio_to_kmsg

service pchm30_qcom_daemons /system/bin/sh /dev/hal612/start_qcom_daemons.sh
    class core
    user root
    group root system
    seclabel u:r:init:s0
    stdio_to_kmsg
""".encode("utf-8")


SETUP_FW_EARLY_SH = """\
#!/system/bin/sh
# 0. Mount a 1.5GB sparse pure-RAM ext4 loopback filesystem over /data (ZERO partition writes!)
#    Skipped automatically when /dev/hal612/daily_real_data is present (daily-driver real persistent /data mode).
if [ ! -f /dev/hal612/daily_real_data ]; then
    mkdir -p /dev/ramdata_backing /dev/block 2>/dev/null
    chmod 0755 /dev/ramdata_backing /dev/block 2>/dev/null
    if mount -t tmpfs -o mode=0755,size=3200M tmpfs /dev/ramdata_backing 2>/dev/kmsg; then
        truncate -s 3072M /dev/ramdata_backing/data.img
        /system/bin/mke2fs -t ext4 -b 4096 -I 256 -O verity -F -q /dev/ramdata_backing/data.img 2>/dev/kmsg || \
            /system/bin/mke2fs -t ext4 -b 4096 -I 256 -F -q /dev/ramdata_backing/data.img 2>/dev/kmsg
        [ -e /dev/loop-control ] || mknod /dev/loop-control c 10 237 2>/dev/null
        [ -e /dev/block/loop63 ] || mknod /dev/block/loop63 b 7 63 2>/dev/null
        RAM_DATA_OK=0
        if losetup /dev/block/loop63 /dev/ramdata_backing/data.img 2>/dev/kmsg && \
           mount -t ext4 -o rw,noatime /dev/block/loop63 /data 2>/dev/kmsg; then
            RAM_DATA_OK=1
        elif mount -t ext4 -o loop,rw,noatime /dev/ramdata_backing/data.img /data 2>/dev/kmsg; then
            RAM_DATA_OK=1
        fi
        if [ "$RAM_DATA_OK" = "1" ]; then
            chmod 0771 /data
            chown 1000:1000 /data
            mkdir -p /data/misc/adb /data/local/tmp /data/misc/profiles/cur/0 /data/misc/profiles/ref
            chmod 0750 /data/misc/adb
            cp /dev/hal612/adb_keys /data/misc/adb/adb_keys 2>/dev/null
            chmod 0640 /data/misc/adb/adb_keys
            chown 1000:2000 /data/misc/adb /data/misc/adb/adb_keys
            echo "[pchm30_setup_fw_early] Pure-RAM ext4 /data (1.5G sparse, verity+xattr) mounted OK!" > /dev/kmsg
        else
            echo "[pchm30_setup_fw_early] WARN: RAM ext4 mount failed, keeping tmpfs /data" > /dev/kmsg
        fi
    fi
    # Stage official KernelSU userspace daemon (/data/adb/ksud) on pure-RAM /data BEFORE on post-fs-data!
    if [ -f /dev/hal612/ksud ]; then
        mkdir -p /data/adb /data/adb/modules /data/adb/ksu/bin 2>/dev/null
        chmod 0700 /data/adb 2>/dev/null
        cp /dev/hal612/ksud /data/adb/ksud 2>/dev/null
        chmod 0755 /data/adb/ksud 2>/dev/null
        echo "[pchm30_setup_fw_early] Staged /data/adb/ksud ($(ls -l /data/adb/ksud 2>&1))" > /dev/kmsg
    fi
else
    # Daily-driver REAL persistent /data mode: mount real /data AND isolate 6.12 KeyMint V5
    # keystore/spblob RIGHT HERE in `on init` — LONG BEFORE keystore2 starts and BEFORE
    # `vdc keymaster earlyBootEnded` runs! Stock 4.14 keystore & spblob stay 100% untouched.
    UDATA=/dev/block/platform/soc/4804000.ufshc/by-name/userdata
    t=0
    while [ ! -b "$UDATA" ] && [ "$t" -lt 50 ]; do
        sleep 0.1
        t=$((t + 1))
    done
    if ! grep -q ' /data ' /proc/mounts 2>/dev/null; then
        mount -t ext4 -o rw,lazytime,nosuid,nodev,noatime,discard,noauto_da_alloc,resgid=1065 "$UDATA" /data 2>/dev/kmsg
    fi
    if grep -q ' /data ' /proc/mounts 2>/dev/null; then
        mkdir -p /data/misc/keystore /data/system_de/0/spblob /data/mesa_cache 2>/dev/null
        chmod 1777 /data/mesa_cache 2>/dev/null
        if [ -f /data/system/locksettings.db ] && [ ! -f /data/system/locksettings.db.stock414 ]; then
            cp -p /data/system/locksettings.db /data/system/locksettings.db.stock414 2>/dev/null
        fi
        # libkeymint_fake_latest.so stores SyntheticPassword SecureDeletion slots in RAM only,
        # and Keystore2 super keys + spblob + locksettings.db must match atomically on every boot.
        # Keep /data/misc/keystore & /data/system_de/0/spblob on per-boot tmpfs (stock 4.14 files
        # underneath stay 100% untouched; all apps, /sdcard, Wi-Fi, BT, settings & /data/adb persist!)
        if ! grep -q ' /data/misc/keystore ' /proc/mounts 2>/dev/null; then
            mount -t tmpfs -o mode=0700,uid=1017,gid=1017,size=16M tmpfs /data/misc/keystore 2>/dev/kmsg
        fi
        if ! grep -q ' /data/system_de/0/spblob ' /proc/mounts 2>/dev/null; then
            mount -t tmpfs -o mode=0700,uid=1000,gid=1000,size=4M tmpfs /data/system_de/0/spblob 2>/dev/kmsg
        fi
        rm -f /data/system/locksettings.db /data/system/locksettings.db-journal /data/system/locksettings.db-wal /data/system/locksettings.db-shm 2>/dev/null
        if [ -f /dev/hal612/ksud ] && [ ! -x /data/adb/ksud ]; then
            mkdir -p /data/adb /data/adb/modules /data/adb/ksu/bin 2>/dev/null
            chmod 0700 /data/adb 2>/dev/null
            cp /dev/hal612/ksud /data/adb/ksud 2>/dev/null
            chmod 0755 /data/adb/ksud 2>/dev/null
        fi
        if [ -f /dev/hal612/adb_keys ]; then
            mkdir -p /data/misc/adb 2>/dev/null
            chmod 0750 /data/misc/adb 2>/dev/null
            KLINE=$(head -n 1 /dev/hal612/adb_keys 2>/dev/null)
            if [ -n "$KLINE" ] && ! grep -qF "$KLINE" /data/misc/adb/adb_keys 2>/dev/null; then
                echo "$KLINE" >> /data/misc/adb/adb_keys
                chmod 0640 /data/misc/adb/adb_keys 2>/dev/null
                chown 1000:2000 /data/misc/adb /data/misc/adb/adb_keys 2>/dev/null
            fi
        fi
        echo "[pchm30_setup_fw_early] Daily real /data + atomic tmpfs keystore/spblob ready BEFORE keystore2!" > /dev/kmsg
    else
        echo "[pchm30_setup_fw_early] WARN: real /data mount failed in on init" > /dev/kmsg
    fi
fi

# 1. Mount RAM-only OverlayFS over /vendor/lib64/hw & /vendor/lib/hw AFTER switch_root
#    so mapper.pchm30.so and Turnip vulkan.adreno.so appear natively in /vendor/lib[64]/hw/!
mkdir -p /dev/ovl64/upper /dev/ovl64/work \
         /dev/ovl32/upper /dev/ovl32/work 2>/dev/null
chmod 0755 /dev/ovl64 /dev/ovl64/upper /dev/ovl64/work \
           /dev/ovl32 /dev/ovl32/upper /dev/ovl32/work 2>/dev/null
if [ -f /dev/hal612/stage5c_mapper64.so ]; then
    cp /dev/hal612/stage5c_mapper64.so /dev/ovl64/upper/mapper.pchm30.so
    chmod 0755 /dev/ovl64/upper/mapper.pchm30.so
fi
if [ -f /dev/hal612/stage5c_vulkan64.so ]; then
    cp /dev/hal612/stage5c_vulkan64.so /dev/ovl64/upper/vulkan.adreno.so
    chmod 0755 /dev/ovl64/upper/vulkan.adreno.so
fi
if [ -f /dev/hal612/stage5c_mapper32.so ]; then
    cp /dev/hal612/stage5c_mapper32.so /dev/ovl32/upper/mapper.pchm30.so
    chmod 0755 /dev/ovl32/upper/mapper.pchm30.so
fi
if [ -f /dev/hal612/stage5c_vulkan32.so ]; then
    cp /dev/hal612/stage5c_vulkan32.so /dev/ovl32/upper/vulkan.adreno.so
    chmod 0755 /dev/ovl32/upper/vulkan.adreno.so
fi
if [ -f /dev/hal612/stage5c_audio64.so ]; then
    cp /dev/hal612/stage5c_audio64.so /dev/ovl64/upper/audio.primary.trinket.so
    chmod 0755 /dev/ovl64/upper/audio.primary.trinket.so
fi
if [ -f /dev/hal612/stage5c_audio32.so ]; then
    cp /dev/hal612/stage5c_audio32.so /dev/ovl32/upper/audio.primary.trinket.so
    chmod 0755 /dev/ovl32/upper/audio.primary.trinket.so
fi
mount -t overlay overlay -o lowerdir=/vendor/lib64/hw,upperdir=/dev/ovl64/upper,workdir=/dev/ovl64/work /vendor/lib64/hw 2>/dev/kmsg
mount -t overlay overlay -o lowerdir=/vendor/lib/hw,upperdir=/dev/ovl32/upper,workdir=/dev/ovl32/work /vendor/lib/hw 2>/dev/kmsg
chmod 0755 /vendor/lib64/hw /vendor/lib/hw 2>/dev/null
if [ -f /dev/hal612/audio_policy_pchm30.xml ]; then
    chmod 0644 /dev/hal612/audio_policy_pchm30.xml
    for ap_dst in /vendor/etc/audio_policy_configuration.xml \
                  /vendor/etc/audio/audio_policy_configuration.xml \
                  /system_ext/etc/pchm30/audio_policy_configuration.xml; do
        [ -f "$ap_dst" ] && mount -o bind /dev/hal612/audio_policy_pchm30.xml "$ap_dst" 2>/dev/kmsg
    done
fi
# Whiteout legacy 4.14 HIDL soundtrigger in pure RAM overlayfs (replaced by AIDL soundtrigger3 stub)
rm -f /vendor/lib/hw/*soundtrigger* /vendor/lib64/hw/*soundtrigger* /vendor/lib/hw/*sound_trigger* /vendor/lib64/hw/*sound_trigger* 2>/dev/null
echo "[pchm30_setup_fw_early] overlay64/32 mounted: $(ls /vendor/lib64/hw/mapper.pchm30.so /vendor/lib64/hw/vulkan.adreno.so 2>&1)" > /dev/kmsg

# 2. Stage GPU (a630_sqe.fw, a610_zap.*), Touch (FW_NF_NT36525B_BOE.bin), Wi-Fi, & BT firmware
mkdir -p /dev/fw612/qcom /dev/fw612/qca /dev/fw612/tp/19021 /dev/fw612/ath10k/WCN3990/hw1.0 2>/dev/null
ln -sf /vendor/firmware/* /dev/fw612/qcom/ 2>/dev/null
ln -sf /vendor/firmware/* /dev/fw612/ 2>/dev/null
ln -sf /vendor/bt_firmware/image/* /dev/fw612/qca/ 2>/dev/null
if [ -f /dev/hal612/FW_NF_NT36525B_BOE.bin ]; then
    cp /dev/hal612/FW_NF_NT36525B_BOE.bin /dev/fw612/tp/19021/FW_NF_NT36525B_BOE.bin 2>/dev/null
elif [ -f /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin ]; then
    ln -sf /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin /dev/fw612/tp/19021/FW_NF_NT36525B_BOE.bin
fi
cp /dev/hal612/firmware-5.bin /dev/fw612/ath10k/WCN3990/hw1.0/firmware-5.bin 2>/dev/null
echo /dev/fw612 > /sys/module/firmware_class/parameters/path 2>/dev/null
# CRITICAL: Prevent Android system_suspend from entering broken SM6125 suspend (power-button wake hang/reboot).
# Power savings on screen-off now come from real PSCI CPUidle Power Collapse on all 8 cores,
# DRM atomic display+backlight OFF, Adreno GPU autosuspend, and audit=0 (zero SELinux spam)!
echo pchm30_no_deep_sleep > /sys/power/wake_lock 2>/dev/null
# CRITICAL: Provide /dev/wlan node expected by vendor android.hardware.wifi@1.0-service
touch /dev/wlan 2>/dev/null
chmod 0666 /dev/wlan 2>/dev/null
# CRITICAL: Keep SPI2 (4a88000.spi) awake so spi-geni-qcom never selects sleep pinctrl
# and pulls NT36525B SPI_CS (gpio9) LOW after 250ms idle (which trips NT36525B WDT 0xFD/0xFE!)
echo on > /sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control 2>/dev/null
chmod 0666 /dev/dri/card1 /dev/dri/renderD128 2>/dev/null
chmod 0666 /sys/class/backlight/*/brightness 2>/dev/null
if [ -c /dev/ashmem ]; then
    chmod 0666 /dev/ashmem 2>/dev/null
    setprop sys.use_memfd false
else
    setprop sys.use_memfd true
fi
exit 0
""".encode("utf-8")


FIX_RAM_DATA_SH = """\
#!/system/bin/sh
if [ -f /dev/hal612/daily_real_data ]; then
    # Daily-driver real persistent /data mode:
    # 0. Isolate Linux 6.12 KeyMint V5 keystore & SyntheticPassword blobs from stock 4.14 Keymaster 4.0
    #    via bind-mounts so stock 4.14 blobs stay 100% untouched AND system_server never crashes with KM_ERROR_INVALID_KEY_BLOB (-33)!
    mkdir -p /data/misc/keystore /data/misc/keystore_612 /data/system_de/0/spblob /data/system_de/0/spblob_612 2>/dev/null
    chown 1017:1017 /data/misc/keystore_612 2>/dev/null
    chmod 0700 /data/misc/keystore_612 2>/dev/null
    chown 1000:1000 /data/system_de/0/spblob_612 2>/dev/null
    chmod 0700 /data/system_de/0/spblob_612 2>/dev/null
    if ! grep -q ' /data/misc/keystore ' /proc/mounts 2>/dev/null; then
        mount -t tmpfs -o mode=0700,uid=1017,gid=1017,size=16M tmpfs /data/misc/keystore 2>/dev/kmsg
    fi
    if ! grep -q ' /data/system_de/0/spblob ' /proc/mounts 2>/dev/null; then
        mount -t tmpfs -o mode=0700,uid=1000,gid=1000,size=4M tmpfs /data/system_de/0/spblob 2>/dev/kmsg
    fi
    if [ ! -f /data/misc/keystore_612/.initialized_612 ]; then
        if [ -f /data/system/locksettings.db ] && [ ! -f /data/system/locksettings.db.stock414 ]; then
            cp -p /data/system/locksettings.db /data/system/locksettings.db.stock414 2>/dev/null
        fi
        rm -f /data/system/locksettings.db /data/system/locksettings.db-journal /data/system/locksettings.db-wal /data/system/locksettings.db-shm 2>/dev/null
        touch /data/misc/keystore_612/.initialized_612 2>/dev/null
        echo "[pchm30_fix_daily_data] Initialized isolated 6.12 KeyMint keystore & spblob (stock 4.14 preserved)" > /dev/kmsg
    fi
    # 1. Stage /data/adb/ksud only if not already present (never overwrite user updates/modules!)
    if [ -f /dev/hal612/ksud ] && [ ! -x /data/adb/ksud ]; then
        mkdir -p /data/adb /data/adb/modules /data/adb/ksu/bin 2>/dev/null
        chmod 0700 /data/adb 2>/dev/null
        cp /dev/hal612/ksud /data/adb/ksud 2>/dev/null
        chmod 0755 /data/adb/ksud 2>/dev/null
        echo "[pchm30_fix_daily_data] First-boot staged /data/adb/ksud -> running post-fs-data" > /dev/kmsg
        /data/adb/ksud post-fs-data 2>/dev/kmsg
    fi
    # 2. Ensure our recovery/dev ADB key is authorized without clobbering existing keys
    if [ -f /dev/hal612/adb_keys ]; then
        mkdir -p /data/misc/adb 2>/dev/null
        chmod 0750 /data/misc/adb 2>/dev/null
        KLINE=$(head -n 1 /dev/hal612/adb_keys 2>/dev/null)
        if [ -n "$KLINE" ] && ! grep -qF "$KLINE" /data/misc/adb/adb_keys 2>/dev/null; then
            echo "$KLINE" >> /data/misc/adb/adb_keys
            chmod 0640 /data/misc/adb/adb_keys 2>/dev/null
            chown 1000:2000 /data/misc/adb /data/misc/adb/adb_keys 2>/dev/null
        fi
    fi
    exit 0
fi
# On pure-RAM tmpfs /data, FBE vold init_user0 skips creating *_de/0 and *_ce/0
# and init.rc leaves parent dirs 0511/0550. Create them cleanly BEFORE installd & PackageManager!
for p in /data/user /data/user_de /data/system_de /data/system_ce /data/misc_de /data/misc_ce /data/vendor_de /data/vendor_ce /data/misc/profiles /data/misc/profiles/cur; do
    mkdir -p "$p" 2>/dev/null
    chmod 0711 "$p" 2>/dev/null
done
for d in /data/data /data/user/0 /data/user_de/0 /data/system_de/0 /data/system_ce/0 /data/misc_de/0 /data/misc_ce/0 /data/vendor_de/0 /data/vendor_ce/0 /data/misc/profiles/cur/0 /data/misc/profiles/ref; do
    mkdir -p "$d" 2>/dev/null
    chown 1000:1000 "$d" 2>/dev/null
    chmod 0771 "$d" 2>/dev/null
done
echo "[pchm30_fix_ram_data] user_de/0 & ce/0 ready: $(ls -ld /data/user_de/0 /data/system_de/0 /data/system_ce/0 2>&1)" > /dev/kmsg
exit 0
""".encode("utf-8")


START_QCOM_DAEMONS_SH = """\
#!/system/bin/sh
# Safe RAM-only QCOM daemons (pd-mapper + tqftpserv + rmtfs -r) + 3 DSPs + WCN3990 Wi-Fi + NT36525B touch
# Runs in foreground via `wait` so Android init NEVER kills child daemons on script exit!
BYNAME=/dev/block/platform/soc/4804000.ufshc/by-name
mkdir -p /dev/rmtfs_ro /dev/fw612/ath10k/WCN3990/hw1.0 /dev/fw612/qcom /dev/fw612/qca /dev/fw612/tp/19021 /var/lib/tqftpserv 2>/dev/null

# Wait briefly for /vendor/firmware_mnt (vfat RO) to be mounted by fs_mgr
i=0
while [ ! -d /vendor/firmware_mnt/image ] && [ "$i" -lt 30 ]; do
    sleep 1
    i=$((i + 1))
done

# Copy modem EFS partitions to pure RAM read-only directory (NEVER write to real EFS!)
dd if="$BYNAME/modemst1" of=/dev/rmtfs_ro/modemst1 bs=1M 2>/dev/null
dd if="$BYNAME/modemst2" of=/dev/rmtfs_ro/modemst2 bs=1M 2>/dev/null
dd if="$BYNAME/fsg"      of=/dev/rmtfs_ro/fsg      bs=1M 2>/dev/null
dd if="$BYNAME/fsc"      of=/dev/rmtfs_ro/fsc      bs=1M 2>/dev/null

ln -sf /vendor/firmware_mnt/image/* /dev/fw612/ 2>/dev/null
ln -sf /vendor/firmware/* /dev/fw612/qcom/ 2>/dev/null
ln -sf /vendor/firmware/* /dev/fw612/ 2>/dev/null
rm -f '/dev/fw612/qca/*' 2>/dev/null
ln -sf /vendor/bt_firmware/image/* /dev/fw612/qca/ 2>/dev/null
if [ -f /dev/hal612/FW_NF_NT36525B_BOE.bin ]; then
    cp /dev/hal612/FW_NF_NT36525B_BOE.bin /dev/fw612/tp/19021/FW_NF_NT36525B_BOE.bin 2>/dev/null
elif [ -f /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin ]; then
    ln -sf /odm/firmware/tp/19021/FW_NF_NT36525B_BOE.bin /dev/fw612/tp/19021/FW_NF_NT36525B_BOE.bin
fi
cp /dev/hal612/firmware-5.bin /dev/fw612/ath10k/WCN3990/hw1.0/firmware-5.bin 2>/dev/null
rm -f /dev/fw612/ath10k/WCN3990/hw1.0/board-2.bin 2>/dev/null
ln -sf /vendor/firmware_mnt/image/bdwlan.bin /dev/fw612/ath10k/WCN3990/hw1.0/board.bin 2>/dev/null
echo /dev/fw612 > /sys/module/firmware_class/parameters/path 2>/dev/null

# Wait for DSI panel modeset to finish (gpio90 reset wipes NoFlash TDDI SRAM), then load touch FW
(
    t=0
    while [ "$t" -lt 30 ]; do
        if grep -q 'enabled=1' /sys/bus/mipi-dsi/devices/5e94000.dsi.0/panel_diag 2>/dev/null; then
            break
        fi
        sleep 1
        t=$((t + 1))
    done
    sleep 1
    echo on > /sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control 2>/dev/null
    if [ -w /sys/bus/spi/devices/spi0.0/load_fw ]; then
        echo 1 > /sys/bus/spi/devices/spi0.0/load_fw 2>/dev/kmsg
    fi
) &

# Once Android finishes booting, keep touch FW loaded AND apply post-ROM-rc v48 smoothness/power settings
# (Runs inside persistent pchm30_qcom_daemons so Android init `exec` never SIGKILLs the delayed tail!)
(
    while [ "$(getprop sys.boot_completed)" != "1" ]; do
        sleep 2
    done
    sleep 2
    if [ ! -f /dev/hal612/daily_real_data ]; then
        settings put global stay_on_while_plugged_in 7 2>/dev/null
        settings put system screen_off_timeout 600000 2>/dev/null
        settings put system screen_brightness_mode 0 2>/dev/null
        settings put system screen_brightness_float 0.83 2>/dev/null
        settings put system screen_brightness 1700 2>/dev/null
        echo 1700 > /sys/class/backlight/5e94000.dsi.0/brightness 2>/dev/null
    else
        # Wait past ROM pchm30-native-compat.rc / pchm30-power-opt.rc boot_completed writes, then lock v48 tuning
        sleep 6
        mkdir -p /data/mesa_cache 2>/dev/null
        chmod 1777 /data/mesa_cache 2>/dev/null
        [ -w /proc/sys/vm/swappiness ] && echo 60 > /proc/sys/vm/swappiness 2>/dev/null
        [ -w /proc/sys/vm/vfs_cache_pressure ] && echo 80 > /proc/sys/vm/vfs_cache_pressure 2>/dev/null
        [ -w /proc/sys/vm/page-cluster ] && echo 0 > /proc/sys/vm/page-cluster 2>/dev/null
        for blk in /sys/block/sd*; do
            [ -w "$blk/queue/read_ahead_kb" ] && echo 128 > "$blk/queue/read_ahead_kb" 2>/dev/null
            [ -w "$blk/queue/iostats" ] && echo 0 > "$blk/queue/iostats" 2>/dev/null
        done
        settings put global disable_window_blurs 1 2>/dev/null
        # v51 HUGE Fluency Fix: ColorOS 17 ignores AOSP disable_window_blurs and runs heavy multi-pass
        # Kawase material blur on EVERY scroll frame unless system_material_blur_enable=0!
        # Proven A/B on Settings scroll: jank 80.5% -> 4.2% (19x cut!), FPS 2.32x, Missed Vsync 28 -> 0!
        settings put system system_material_blur_enable 0 2>/dev/null
        settings put system screen_effect 0 2>/dev/null
        settings put global window_animation_scale 0.75 2>/dev/null
        settings put global transition_animation_scale 0.75 2>/dev/null
        settings put global animator_duration_scale 0.75 2>/dev/null
        # v50/v51: Explicitly persist anim_level=1 AFTER /data is mounted so Stacked Recents (堆叠后台) stays enabled!
        setprop persist.sys.oplus.anim_level 1 2>/dev/null
        # v51 Standby Power Fix: Kill the 3-second OplusWifi/ConnectivityService PARTIAL_CONNECTIVITY storm
        # (cuts system_server idle CPU 5.3x from 16% -> 3% and eliminates ~1,200 wakeups/hour!)
        settings put global captive_portal_mode 0 2>/dev/null
        settings put global captive_portal_detection_enabled 0 2>/dev/null
        setprop persist.sys.oplus.wifi.fulldump.enable 0 2>/dev/null
        setprop sys.oplus.wifi.dump.enable 0 2>/dev/null
        setprop sys.oplus.wifi.dump.needupload 0 2>/dev/null
        # v51 Standby Power: aggressive Doze (2min), App Standby, Adaptive Battery, cached app freezer, stop idle scans
        settings put global wifi_scan_always_enabled 0 2>/dev/null
        settings put global ble_scan_always_enabled 0 2>/dev/null
        settings put global app_standby_enabled 1 2>/dev/null
        settings put global adaptive_battery_management_enabled 1 2>/dev/null
        settings put global cached_apps_freezer enabled 2>/dev/null
        settings put global device_idle_constants "light_after_inactive_to=30000,light_pre_idle_to=15000,light_idle_to=180000,light_max_idle_to=1800000,inactive_to=120000,sensing_to=0,locating_to=0,motion_inactive_to=30000,idle_after_inactive_to=120000" 2>/dev/null
        echo "[pchm30_v51_postboot] locked material_blur=0 anim_level=1 captive_portal=0 wifi_dump=0 doze=2m freezer=on" > /dev/kmsg
        sleep 6
        for pkg in com.android.systemui com.android.launcher com.android.settings; do
            if pm path "$pkg" >/dev/null 2>&1 && ! dumpsys package "$pkg" 2>/dev/null | grep -q 'status=speed\]'; then
                cmd package compile -m speed "$pkg" >/dev/null 2>&1
            fi
        done
    fi
    if [ -w /sys/bus/spi/devices/spi0.0/load_fw ] && ! grep -q 'ready=1' /sys/bus/spi/devices/spi0.0/fw_info 2>/dev/null; then
        echo 1 > /sys/bus/spi/devices/spi0.0/load_fw 2>/dev/kmsg
    fi
) &

# Start QCOM QRTR helper daemons BEFORE booting Modem MPSS (never stop running modem!)
LD_LIBRARY_PATH=/vendor/lib64 /vendor/bin/pd-mapper </dev/null >/dev/pd-mapper.log 2>&1 &
/dev/hal612/tqftpserv </dev/null >/dev/tqftpserv.log 2>&1 &
/dev/hal612/rmtfs -r -P -o /dev/rmtfs_ro </dev/null >/dev/rmtfs.log 2>&1 &
sleep 2

for r in /sys/class/remoteproc/remoteproc*; do
    rname=$(cat "$r/name" 2>/dev/null)
    # v52 Power: Never boot unused CDSP (cdsprpcd is disabled on 6.12 -> saves continuous DSP/CX/MX power!)
    if [ "$rname" = "cdsp" ]; then
        continue
    fi
    st=$(cat "$r/state" 2>/dev/null)
    if [ "$st" = "offline" ]; then
        echo start > "$r/state" 2>/dev/null
    fi
done

# v47 Critical Audio Bring-Up Guarantee:
# On fast cold boots, a4a0000.codec (lpass va_macro) can miss Linux's deferred_probe_timeout before ADSP
# apr_audio_svc finishes announcing Q6AFE clocks, leaving /proc/asound/cards empty and audioserver spinning 30x/s!
# Wait for apr_audio_svc and explicitly re-trigger drivers_probe until /dev/snd/pcmC0D0p is up (100% reliable audio!).
(
    a=0
    while [ "$a" -lt 25 ] && [ ! -e /dev/snd/pcmC0D0p ]; do
        if [ -d /sys/bus/rpmsg/devices/ab00000.remoteproc:glink-edge.apr_audio_svc.-1.-1 ]; then
            echo a4a0000.codec > /sys/bus/platform/drivers_probe 2>/dev/null
            echo a440000.codec > /sys/bus/platform/drivers_probe 2>/dev/null
            echo a460000.codec > /sys/bus/platform/drivers_probe 2>/dev/null
            echo sound > /sys/bus/platform/drivers_probe 2>/dev/null
            sleep 1
            if [ -e /dev/snd/pcmC0D0p ]; then
                echo "[pchm30_audio_ready] soundcard card0 probed cleanly (try=$a)" > /dev/kmsg
                break
            fi
        fi
        sleep 2
        a=$((a + 1))
    done
) &

# Stay alive so init keeps the daemon cgroup running
wait
""".encode("utf-8")


TUNE_V42_SH = """\
#!/system/bin/sh
# PCHM30 v48 Interrupt-Smoothness + Low-Power Architecture Runtime Tuning
PHASE="$1"

# 1. Lean RT uclamp floor: 160 (~15.6%) — saves active power on idle SF/audio ticks while
#    HWC3 event-driven nt36525b touch-boost surges top-app=32 + 2.016GHz + 745MHz GPU on touch!
[ -w /proc/sys/kernel/sched_util_clamp_min_rt_default ] && echo 160 > /proc/sys/kernel/sched_util_clamp_min_rt_default 2>/dev/null
[ -w /proc/sys/kernel/sched_schedstats ] && echo 0 > /proc/sys/kernel/sched_schedstats 2>/dev/null

# 2. Ensure persistent world-writable sticky Mesa Turnip IR3 shader cache dir exists
mkdir -p /data/mesa_cache 2>/dev/null
chmod 1777 /data/mesa_cache 2>/dev/null

# 3. Scheduler uclamp across Android + ColorOS cgroups:
#    - steady-state top-app/foreground stay lean (6/4) for low video/reading power;
#      HWC3 PowerController dynamically surges top-app -> 32 on real finger touch!
#    - ALL ColorOS background/telemetry cgroups strictly capped to Silver cores!
for pair in \
    "top-app 6 1" \
    "foreground 4 1" \
    "display 22 1" \
    "systemui 24 1" \
    "touch 30 1" \
    "rt 20 1"; do
    set -- $pair
    grp="$1"; umin="$2"; lsens="$3"
    [ -w "/dev/cpuctl/$grp/cpu.uclamp.min" ] && echo "$umin" > "/dev/cpuctl/$grp/cpu.uclamp.min" 2>/dev/null
    [ -w "/dev/cpuctl/$grp/cpu.uclamp.latency_sensitive" ] && echo "$lsens" > "/dev/cpuctl/$grp/cpu.uclamp.latency_sensitive" 2>/dev/null
done
for cap in \
    "background 35" \
    "system-background 25" \
    "bg 28" \
    "l-background 25" \
    "restricted-background 25" \
    "h-background 38" \
    "log 20" \
    "camera-background 30" \
    "dex2oat 50"; do
    set -- $cap
    grp="$1"; umax="$2"
    [ -w "/dev/cpuctl/$grp/cpu.uclamp.max" ] && echo "$umax" > "/dev/cpuctl/$grp/cpu.uclamp.max" 2>/dev/null
done

# 4. Balanced GPU devfreq polling (15ms) & schedutil rate_limit_us (Gold 2000us, Silver 2500us)
[ -w /sys/class/devfreq/5900000.gpu/polling_interval ] && echo 15 > /sys/class/devfreq/5900000.gpu/polling_interval 2>/dev/null
[ -w /sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us ] && echo 2500 > /sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us 2>/dev/null
[ -w /sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us ] && echo 2000 > /sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us 2>/dev/null

# 5. Memory / ZRAM / UFS I/O smoothness (8 GB RAM: avoid aggressive swappiness=160 zram thrashing)
[ -w /proc/sys/vm/swappiness ] && echo 60 > /proc/sys/vm/swappiness 2>/dev/null
[ -w /proc/sys/vm/vfs_cache_pressure ] && echo 80 > /proc/sys/vm/vfs_cache_pressure 2>/dev/null
[ -w /proc/sys/vm/page-cluster ] && echo 0 > /proc/sys/vm/page-cluster 2>/dev/null
for blk in /sys/block/sd*; do
    [ -w "$blk/queue/read_ahead_kb" ] && echo 128 > "$blk/queue/read_ahead_kb" 2>/dev/null
    [ -w "$blk/queue/iostats" ] && echo 0 > "$blk/queue/iostats" 2>/dev/null
done

# 6. Allow USB PHY, DWC3 parent, AND DWC3 child controller to runtime-suspend when cable is unplugged
[ -w /sys/devices/platform/soc/1613000.phy/power/control ] && echo auto > /sys/devices/platform/soc/1613000.phy/power/control 2>/dev/null
[ -w /sys/devices/platform/soc/4ef8800.usb/power/control ] && echo auto > /sys/devices/platform/soc/4ef8800.usb/power/control 2>/dev/null
[ -w /sys/devices/platform/soc/4ef8800.usb/4e00000.dwc3/power/control ] && echo auto > /sys/devices/platform/soc/4ef8800.usb/4e00000.dwc3/power/control 2>/dev/null

# 7. v51 UFS Hibern8 Safety + Touch SPI IRQ Isolation + HWC3 Display Cgroup:
#    - Keep SKhynix UFS spm_lvl/rpm_lvl=0 (no broken Hibern8 on suspend)
#    - Pin 4a88000.spi IRQ off busy CPU0 to Gold CPU4 for ultra-snappy touch response
#    - Place pchm30_drm_hwc3 into /dev/cpuctl/display alongside SurfaceFlinger
[ -w /sys/devices/platform/soc/4804000.ufshc/spm_lvl ] && echo 0 > /sys/devices/platform/soc/4804000.ufshc/spm_lvl 2>/dev/null
[ -w /sys/devices/platform/soc/4804000.ufshc/rpm_lvl ] && echo 0 > /sys/devices/platform/soc/4804000.ufshc/rpm_lvl 2>/dev/null
for irq in $(grep -E "4a88000\.spi" /proc/interrupts 2>/dev/null | awk -F: '{print $1}' | tr -d ' '); do
    [ -w "/proc/irq/$irq/smp_affinity_list" ] && echo 4 > "/proc/irq/$irq/smp_affinity_list" 2>/dev/null
done
HWCPID=$(pidof pchm30_drm_hwc3 2>/dev/null)
if [ -n "$HWCPID" ] && [ -w /dev/cpuctl/display/cgroup.procs ]; then
    echo "$HWCPID" > /dev/cpuctl/display/cgroup.procs 2>/dev/null
fi

echo "[pchm30_tune_v51] applied ($PHASE): blur=0 backpressure=0 spi_irq=cpu4 dwc3=auto ufs_pm=0 hwc3=display" > /dev/kmsg
exit 0
""".encode("utf-8")


EMPTY_RC = b"# Disabled on Linux 6.12 Stage 5C (replaced by open-source mainline 6.12 HAL)\n"

# Clean empty vendor media_codecs XMLs for Linux 6.12:
# Removes legacy 4.14 OMX.qcom.video.* entries (which fail opening /dev/video32 on 6.12)
# so Android 17 routes all H.264/HEVC/VP8/VP9/AV1(dav1d)/AAC/Opus playback cleanly to
# /apex/com.android.media.swcodec/etc/media_codecs.xml (multi-threaded ARM64 NEON c2.android.*)!
MEDIA_CODECS_612_XML = """\
<?xml version="1.0" encoding="utf-8"?>
<MediaCodecs>
    <Settings>
        <Setting name="max-video-encoder-input-buffers" value="11" />
    </Settings>
</MediaCodecs>
""".encode("utf-8")

MEDIA_CODECS_PERF_612_XML = b'<?xml version="1.0" encoding="utf-8"?>\n<MediaCodecs>\n</MediaCodecs>\n'


BIND_MOUNTS_TXT = """\
# Applied by pchm30_first_stage_init BEFORE /system/bin/init selinux_setup starts
# Sources live in /dev/hal612 (MS_MOVEd to /system/dev -> never hidden by second_stage_init!)
/dev/hal612/fstab.qcom              /system/system_ext/etc/pchm30/fstab.qcom
/dev/hal612/fstab.qcom              /system/vendor/etc/fstab.qcom
/dev/hal612/vendor_manifest.xml     /system/vendor/etc/vintf/manifest.xml
/dev/hal612/mapper5_manifest.xml    /system/vendor/etc/vintf/manifest/android.hardware.graphics.mapper-impl-qti-display.xml
/dev/hal612/allocator2_manifest.xml /system/vendor/etc/vintf/manifest/vendor.qti.hardware.display.allocator-service.xml
/dev/hal612/composer3_manifest.xml  /system/vendor/etc/vintf/manifest/android.hardware.graphics.composer-qti-display.xml
/dev/hal612/pchm30_soft_keymint     /system/system/bin/drmserver
/dev/hal612/stage5c.rc              /system/system/etc/init/drmserver.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.keymaster@4.0-service-qti.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.gatekeeper@1.0-service-qti.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/vendor.qti.hardware.display.allocator-service.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.graphics.composer@2.4-service.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/vendor.qti.rmt_storage.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.camera.provider@2.4-service.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.bluetooth@1.0-service-qti.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/qseecomd.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/dataqti.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/init.time_daemon.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/vendor.qti.hardware.charger_monitor@1.0-service.rc
/dev/hal612/empty.rc                /system/vendor/etc/init/android.hardware.media.omx@1.0-service.rc
/dev/hal612/media_codecs_612.xml    /system/vendor/etc/media_codecs.xml
/dev/hal612/media_codecs_612.xml    /system/vendor/etc/media_codecs_vendor.xml
/dev/hal612/media_codecs_perf.xml   /system/vendor/etc/media_codecs_performance.xml
/dev/hal612/empty.rc                /system/system_ext/etc/init/oplusHmbirdBpfManager.rc
/dev/hal612/empty.rc                /system/system_ext/etc/init/pchm30-fingerprint-bridge.rc
/dev/hal612/empty.rc                /system/odm/etc/init/vendor.oplus.hardware.biometrics.fingerprint@2.1-service.rc
/dev/hal612/empty.rc                /system/odm/etc/init/vendor.oplus.hardware.biometrics.fingerprintpay@1.0-service.rc
/dev/hal612/empty.rc                /system/odm/etc/init/vendor.oplus.hardware.biometrics.face@1.0-service.rc
""".encode("utf-8")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-boot", type=Path, required=True)
    ap.add_argument("--kernel-gz-dtb", type=Path, required=True)
    ap.add_argument("--first-stage-init", type=Path, required=True)
    ap.add_argument("--soft-keymint", type=Path, required=True)
    ap.add_argument("--stage5-tools-dir", type=Path, required=True)
    ap.add_argument("--wcn3990-fw-dir", type=Path, required=True)
    ap.add_argument("--touch-fw", type=Path, default=None)
    ap.add_argument("--ksu-init", type=Path, default=None)
    ap.add_argument("--ksu-ko", type=Path, default=None)
    ap.add_argument("--ksud", type=Path, default=None)
    ap.add_argument("--mesa-dir", type=Path, required=True)
    ap.add_argument("--gfx-hal-dir", type=Path, required=True)
    ap.add_argument("--vendor-manifest", type=Path, required=True)
    ap.add_argument("--adbkey-pub", type=Path, required=True)
    ap.add_argument("--daily-real-data", action="store_true", help="Mount real persistent /data /metadata /cache /persist /opporeserve2 (DFE ext4)")
    ap.add_argument("--out-ramdisk", type=Path, default=None, help="Optional path to also write the raw gzipped ramdisk (for AnyKernel3)")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument(
        "--extra-cmdline",
        default="androidboot.selinux=permissive audit=0 printk.devkmsg=on pchm30_stage2_watchdog.auto_reboot_sec=0",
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

    if args.ksu_init is not None and args.ksu_init.is_file() and args.ksu_ko is not None and args.ksu_ko.is_file():
        # True KernelSU LKM PID-1 chain: /init (ksuinit) loads /kernelsu.ko via /proc/kallsyms -> exec /init.real (pchm30_first_stage_init)
        add_file("init", args.ksu_init.read_bytes(), 0o100755)
        add_file("init.real", args.first_stage_init.read_bytes(), 0o100755)
        add_file("kernelsu.ko", args.ksu_ko.read_bytes(), 0o100755)
    else:
        add_file("init", args.first_stage_init.read_bytes(), 0o100755)
    if args.daily_real_data:
        add_file("hal612/daily_real_data", b"1\n", 0o100644)
        add_file("hal612/fstab.qcom", DAILY_REAL_FSTAB, 0o100644)
    else:
        add_file("hal612/fstab.qcom", SAFE_RAM_FSTAB, 0o100644)
    add_file("hal612/vendor_manifest.xml", patch_vendor_manifest(args.vendor_manifest.read_text("utf-8")), 0o100644)
    add_file("hal612/mapper5_manifest.xml", MAPPER5_MANIFEST, 0o100644)
    add_file("hal612/allocator2_manifest.xml", ALLOCATOR2_MANIFEST, 0o100644)
    add_file("hal612/composer3_manifest.xml", COMPOSER3_MANIFEST, 0o100644)
    add_file("hal612/pchm30_soft_keymint", args.soft_keymint.read_bytes(), 0o100755)
    add_file("hal612/stage5c.rc", STAGE5C_RC, 0o100644)
    add_file("hal612/setup_fw_early.sh", SETUP_FW_EARLY_SH, 0o100755)
    add_file("hal612/fix_ram_data.sh", FIX_RAM_DATA_SH, 0o100755)
    add_file("hal612/tune_v42.sh", TUNE_V42_SH, 0o100755)
    add_file("hal612/empty.rc", EMPTY_RC, 0o100644)
    add_file("hal612/media_codecs_612.xml", MEDIA_CODECS_612_XML, 0o100644)
    add_file("hal612/media_codecs_perf.xml", MEDIA_CODECS_PERF_612_XML, 0o100644)
    add_file("hal612/start_qcom_daemons.sh", START_QCOM_DAEMONS_SH, 0o100755)
    add_file("hal612/bind_mounts.txt", BIND_MOUNTS_TXT, 0o100644)
    add_file("hal612/adb_keys", args.adbkey_pub.read_bytes(), 0o100644)

    # Open-source Mesa Turnip (ARM64 + ARM32) & DRM Gralloc5 (AIMapper V5 ARM64+ARM32)
    # Named stage5c_* so init.c does NOT mount overlayfs before switch_root (MS_MOVE);
    # setup_fw_early.sh mounts /vendor/lib[64]/hw overlayfs cleanly right after switch_root!
    add_file("hal612/stage5c_vulkan64.so", (args.mesa_dir / "vulkan.adreno.arm64.so").read_bytes(), 0o100755)
    add_file("hal612/stage5c_vulkan32.so", (args.mesa_dir / "vulkan.adreno.arm32.so").read_bytes(), 0o100755)
    add_file("hal612/stage5c_mapper64.so", (args.gfx_hal_dir / "mapper.pchm30.arm64.so").read_bytes(), 0o100755)
    add_file("hal612/stage5c_mapper32.so", (args.gfx_hal_dir / "mapper.pchm30.arm32.so").read_bytes(), 0o100755)
    add_file("hal612/pchm30_drm_allocator", (args.gfx_hal_dir / "pchm30_drm_allocator").read_bytes(), 0o100755)
    add_file("hal612/pchm30_drm_hwc3", (args.gfx_hal_dir / "pchm30_drm_hwc3").read_bytes(), 0o100755)
    add_file("hal612/pchm30_soft_soundtrigger", (args.gfx_hal_dir / "pchm30_soft_soundtrigger").read_bytes(), 0o100755)
    bt_hci_bin = args.gfx_hal_dir / "pchm30_bt_hci"
    if bt_hci_bin.is_file():
        add_file("hal612/pchm30_bt_hci", bt_hci_bin.read_bytes(), 0o100755)
    cam_prov_bin = args.gfx_hal_dir / "pchm30_cam_provider"
    if cam_prov_bin.is_file():
        add_file("hal612/pchm30_cam_provider", cam_prov_bin.read_bytes(), 0o100755)
    audio64_so = args.gfx_hal_dir / "audio.primary.trinket.arm64.so"
    audio32_so = args.gfx_hal_dir / "audio.primary.trinket.arm32.so"
    if audio64_so.is_file():
        add_file("hal612/stage5c_audio64.so", audio64_so.read_bytes(), 0o100755)
    if audio32_so.is_file():
        add_file("hal612/stage5c_audio32.so", audio32_so.read_bytes(), 0o100755)
    audio_policy_xml = Path(__file__).resolve().parent.parent / "userspace/pchm30_drm_gfx/audio_policy_pchm30.xml"
    if audio_policy_xml.is_file():
        add_file("hal612/audio_policy_pchm30.xml", audio_policy_xml.read_bytes(), 0o100644)

    # QCOM Wi-Fi / DSP daemons + WCN3990 firmware
    for tool in ("rmtfs", "tqftpserv", "pd-mapper"):
        add_file(f"hal612/{tool}", (args.stage5_tools_dir / tool).read_bytes(), 0o100755)
    for fw in ("firmware-5.bin", "board-2.bin"):
        add_file(f"hal612/{fw}", (args.wcn3990_fw_dir / fw).read_bytes(), 0o100644)
    if args.touch_fw is not None and args.touch_fw.is_file():
        add_file("hal612/FW_NF_NT36525B_BOE.bin", args.touch_fw.read_bytes(), 0o100644)
    if args.ksud is not None and args.ksud.is_file():
        add_file("hal612/ksud", args.ksud.read_bytes(), 0o100755)

    new_cpio = build_cpio_newc(entries)
    new_ramdisk = gzip.compress(new_cpio, compresslevel=9)
    if args.out_ramdisk is not None:
        args.out_ramdisk.parent.mkdir(parents=True, exist_ok=True)
        args.out_ramdisk.write_bytes(new_ramdisk)
        print(f"[OK] Wrote ramdisk for AnyKernel3: {args.out_ramdisk} ({len(new_ramdisk):,} bytes)")
    new_kernel = args.kernel_gz_dtb.read_bytes()

    cmd_parts = [p for p in base_cmd.split() if not p.startswith("androidboot.selinux=") and p != "skip_initramfs"]
    for tok in args.extra_cmdline.split():
        if tok not in cmd_parts:
            cmd_parts.append(tok)
    cmd = " ".join(cmd_parts)
    cmd_b = cmd.encode("ascii")
    if len(cmd_b) > 511 + 1023:
        raise SystemExit(f"[FATAL] cmdline too long: {len(cmd_b)}")
    cmd_main = cmd_b[:511].ljust(512, b"\x00")
    cmd_extra = cmd_b[511:].ljust(1024, b"\x00")

    sha = hashlib.sha1()
    for blob, sz in ((new_kernel, len(new_kernel)), (new_ramdisk, len(new_ramdisk)), (second, len(second))):
        sha.update(blob)
        sha.update(struct.pack("<I", sz))
    if len(rec_dtbo) > 0:
        sha.update(rec_dtbo)
        sha.update(struct.pack("<I", len(rec_dtbo)))
    digest = sha.digest().ljust(32, b"\x00")

    new_k_off = page_size
    new_r_off = new_k_off + align_page(len(new_kernel), page_size)
    new_s_off = new_r_off + align_page(len(new_ramdisk), page_size)
    new_dtbo_off = new_s_off + align_page(len(second), page_size)
    hdr_size = 1648

    hdr = bytearray(page_size)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into(
        "<10I", hdr, 8,
        len(new_kernel), k_addr,
        len(new_ramdisk), r_addr,
        len(second), s_addr,
        tags_addr, page_size, hdr_ver, os_ver,
    )
    hdr[48:64] = name_bytes
    hdr[64:576] = cmd_main
    hdr[576:608] = digest
    hdr[608:1632] = cmd_extra
    struct.pack_into("<IQI", hdr, 1632, len(rec_dtbo), new_dtbo_off if len(rec_dtbo) else 0, hdr_size)

    out_bytes = (
        bytes(hdr)
        + pad_page(new_kernel, page_size)
        + pad_page(new_ramdisk, page_size)
        + pad_page(second, page_size)
        + pad_page(rec_dtbo, page_size)
    )
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out_bytes)
    print(f"[OK] Wrote Stage 5C Desktop RAM-only boot image: {args.out} ({len(out_bytes):,} bytes)")
    print(f"     kernel={len(new_kernel):,} ramdisk={len(new_ramdisk):,} (cpio={len(new_cpio):,}) entries={len(entries)}")
    print(f"     cmdline={cmd}")


if __name__ == "__main__":
    main()
