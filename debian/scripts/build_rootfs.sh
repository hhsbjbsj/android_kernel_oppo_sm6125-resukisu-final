#!/usr/bin/env bash
set -Eeuo pipefail

# Build native Debian 13 (Trixie) ARM64 + Phosh Wayland Mobile Desktop rootfs for OPPO A11x (PCHM30 / SM6125)
OUT_IMG="${1:?Usage: $0 <output-ext4.img> <fw-dir>}"
FW_DIR="${2:?Usage: $0 <output-ext4.img> <fw-dir>}"
IMG_SIZE_MB="${IMG_SIZE_MB:-7168}"
ROOTDIR="$(mktemp -d /tmp/pchm30-debian-root.XXXXXX)"

cleanup() {
    set +e
    for m in dev/pts dev proc sys run; do
        mountpoint -q "$ROOTDIR/$m" && umount -lf "$ROOTDIR/$m"
    done
    mountpoint -q "$ROOTDIR" && umount -lf "$ROOTDIR"
    rm -rf "$ROOTDIR"
}
trap cleanup EXIT

echo "=== 1. Creating ${IMG_SIZE_MB} MiB ext4 image: $OUT_IMG ==="
truncate -s "${IMG_SIZE_MB}M" "$OUT_IMG"
mkfs.ext4 -F -L "debian-pchm30" -O ^metadata_csum_seed "$OUT_IMG"
mount -o loop "$OUT_IMG" "$ROOTDIR"

echo "=== 2. Bootstrapping Debian 13 (Trixie) arm64 base via mmdebstrap ==="
mmdebstrap \
    --arch=arm64 \
    --variant=minbase \
    --components="main,contrib,non-free,non-free-firmware" \
    --include="systemd,systemd-sysv,udev,dbus,dbus-user-session,sudo,locales,tzdata,openssh-server,ca-certificates,curl,wget,nano,vim-tiny,htop,git,python3,iproute2,iputils-ping,net-tools,dnsmasq-base,iw,wpasupplicant,network-manager,bluez,rfkill,kmod,e2fsprogs,util-linux,procps,psmisc,less,bash-completion,initramfs-tools" \
    trixie "$ROOTDIR" "http://deb.debian.org/debian"

# Mount pseudo-filesystems for chroot package installation
mount --bind /dev "$ROOTDIR/dev"
mount --bind /dev/pts "$ROOTDIR/dev/pts"
mount -t proc proc "$ROOTDIR/proc"
mount -t sysfs sysfs "$ROOTDIR/sys"
mount -t tmpfs tmpfs "$ROOTDIR/run"

# Disable service auto-start during chroot apt install
cat > "$ROOTDIR/usr/sbin/policy-rc.d" <<'EOF'
#!/bin/sh
exit 101
EOF
chmod 0755 "$ROOTDIR/usr/sbin/policy-rc.d"

# Configure apt sources (Debian Trixie + security + updates)
cat > "$ROOTDIR/etc/apt/sources.list" <<'EOF'
deb http://deb.debian.org/debian trixie main contrib non-free non-free-firmware
deb http://deb.debian.org/debian trixie-updates main contrib non-free non-free-firmware
deb http://deb.debian.org/debian-security trixie-security main contrib non-free non-free-firmware
EOF

echo "=== 3. Installing Phosh Wayland Mobile Desktop, Mesa Freedreno, PipeWire, QCOM Daemons & Chinese Fonts ==="
chroot "$ROOTDIR" /usr/bin/env DEBIAN_FRONTEND=noninteractive bash -euxo pipefail -c '
    apt-get update

    # Core Qualcomm mainline userspace daemons (official Debian arm64 packages)
    apt-get install -y --no-install-recommends \
        qrtr-tools rmtfs tqftpserv protection-domain-mapper

    # Hardware-accelerated Mesa Freedreno / Turnip (Adreno 610) + Wayland/DRM tools
    apt-get install -y --no-install-recommends \
        mesa-vulkan-drivers libgl1-mesa-dri libegl-mesa0 libgles2 \
        mesa-utils kmscube libinput-tools evtest

    # PipeWire Audio + ALSA
    apt-get install -y --no-install-recommends \
        pipewire pipewire-pulse pipewire-alsa wireplumber alsa-utils alsa-ucm-conf

    # Phosh Mobile Wayland Desktop + Essential Apps
    apt-get install -y --no-install-recommends \
        phosh-core phosh phoc squeekboard phosh-mobile-settings \
        gnome-control-center gnome-console nautilus gnome-text-editor loupe \
        firefox-esr network-manager-gnome upower polkitd xdg-desktop-portal-gtk \
        gvfs gvfs-backends libnotify-bin

    # Chinese fonts, emoji & locale support
    apt-get install -y --no-install-recommends \
        fonts-noto-cjk fonts-noto-color-emoji fonts-dejavu-core

    # Configure locales (zh_CN.UTF-8 + en_US.UTF-8) and Asia/Shanghai timezone
    sed -i "s/^# *zh_CN.UTF-8/zh_CN.UTF-8/" /etc/locale.gen
    sed -i "s/^# *en_US.UTF-8/en_US.UTF-8/" /etc/locale.gen
    locale-gen
    update-locale LANG=zh_CN.UTF-8 LC_MESSAGES=zh_CN.UTF-8
    ln -sf /usr/share/zoneinfo/Asia/Shanghai /etc/localtime
    echo "Asia/Shanghai" > /etc/timezone

    # Create hostname & hosts
    echo "pchm30-debian" > /etc/hostname
    cat > /etc/hosts <<H
127.0.0.1 localhost pchm30-debian
::1       localhost ip6-localhost ip6-loopback pchm30-debian
H

    # Create user debian (PIN-friendly password 1234 for Phosh lockscreen) + root password debian
    useradd -m -s /bin/bash -G sudo,video,render,audio,input,netdev,plugdev,bluetooth,tty debian || true
    echo "debian:1234" | chpasswd
    echo "root:debian" | chpasswd
    echo "debian ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/90-debian-nopasswd
    chmod 0440 /etc/sudoers.d/90-debian-nopasswd

    # Enable password SSH for both root and debian over USB/Wi-Fi
    mkdir -p /etc/ssh/sshd_config.d
    cat > /etc/ssh/sshd_config.d/90-pchm30.conf <<S
PermitRootLogin yes
PasswordAuthentication yes
UseDNS no
S

    apt-get clean
    rm -rf /var/lib/apt/lists/*
'

echo "=== 4. Installing PCHM30 Firmware, Hardware Bring-up, USB Gadget SSH, Audio & Phosh Config ==="

# Bundle Touch + Wi-Fi firmware blobs directly into rootfs
mkdir -p "$ROOTDIR/usr/lib/firmware/tp/19021" \
         "$ROOTDIR/usr/lib/firmware/ath10k/WCN3990/hw1.0" \
         "$ROOTDIR/usr/lib/firmware/qcom" \
         "$ROOTDIR/usr/lib/firmware/qca" \
         "$ROOTDIR/mnt/android-modem" \
         "$ROOTDIR/mnt/android-vendor" \
         "$ROOTDIR/mnt/android-bt" \
         "$ROOTDIR/mnt/android-data"

cp -f "$FW_DIR/FW_NF_NT36525B_BOE.bin" "$ROOTDIR/usr/lib/firmware/tp/19021/FW_NF_NT36525B_BOE.bin"
cp -f "$FW_DIR/firmware-5.bin" "$ROOTDIR/usr/lib/firmware/ath10k/WCN3990/hw1.0/firmware-5.bin"

# Critical Mesa Adreno 610 environment (noubwc prevents black buffers!)
cat > "$ROOTDIR/etc/environment" <<'EOF'
LANG=zh_CN.UTF-8
TU_DEBUG=gmem,noubwc
FD_MESA_DEBUG=noubwc
MOZ_ENABLE_WAYLAND=1
QT_QPA_PLATFORM=wayland
GDK_BACKEND=wayland
EOF

# 4a. USB RNDIS Gadget Networking + DHCP (172.16.42.1) for reliable Windows/Linux USB SSH
cat > "$ROOTDIR/usr/local/sbin/pchm30-usb-gadget.sh" <<'EOF'
#!/usr/bin/env bash
set -u
modprobe libcomposite 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config 2>/dev/null || true

G=/sys/kernel/config/usb_gadget/g1
if [ -d "$G" ] && [ -s "$G/UDC" ]; then
    echo "" > "$G/UDC" 2>/dev/null || true
fi

mkdir -p "$G/strings/0x409" "$G/configs/c.1/strings/0x409" "$G/functions/rndis.usb0"
echo 0x18d1 > "$G/idVendor"
echo 0x4ee7 > "$G/idProduct"
echo 0x0200 > "$G/bcdUSB"
echo 0xef > "$G/bDeviceClass"
echo 0x02 > "$G/bDeviceSubClass"
echo 0x01 > "$G/bDeviceProtocol"
echo "OPPO-PCHM30" > "$G/strings/0x409/manufacturer"
echo "PCHM30 Debian 13 ARM64" > "$G/strings/0x409/product"
echo "5b6c7899" > "$G/strings/0x409/serialnumber"
echo "RNDIS" > "$G/configs/c.1/strings/0x409/configuration"
echo 500 > "$G/configs/c.1/MaxPower"

# Windows OS Descriptors so Windows automatically loads usb8023 / RNDIS without manual INF!
echo 1 > "$G/os_desc/use" 2>/dev/null || true
echo 0xcd > "$G/os_desc/b_vendor_code" 2>/dev/null || true
echo "MSFT100" > "$G/os_desc/qw_sign" 2>/dev/null || true
echo "RNDIS" > "$G/functions/rndis.usb0/os_desc/interface.rndis/compatible_id" 2>/dev/null || true
echo "5162001" > "$G/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id" 2>/dev/null || true
ln -sf "$G/configs/c.1" "$G/os_desc/c.1" 2>/dev/null || true

ln -sf "$G/functions/rndis.usb0" "$G/configs/c.1/rndis.usb0" 2>/dev/null || true

UDC=""
for i in $(seq 1 30); do
    UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1 || true)
    [ -n "$UDC" ] && break
    sleep 0.2
done
if [ -n "$UDC" ]; then
    echo "$UDC" > "$G/UDC" 2>/dev/null || true
fi

sleep 1
ip link set usb0 up 2>/dev/null || true
ip addr flush dev usb0 2>/dev/null || true
ip addr add 172.16.42.1/24 dev usb0 2>/dev/null || true

# Start lightweight DHCP server on usb0 so host PC gets 172.16.42.2 automatically
pkill -f "dnsmasq.*usb0" 2>/dev/null || true
if command -v dnsmasq >/dev/null 2>&1; then
    dnsmasq --interface=usb0 --bind-interfaces --port=0 \
        --dhcp-range=172.16.42.2,172.16.42.20,255.255.255.0,12h \
        --dhcp-option=3 --dhcp-option=6 \
        --pid-file=/run/dnsmasq-usb0.pid 2>/dev/null || true
fi
EOF
chmod 0755 "$ROOTDIR/usr/local/sbin/pchm30-usb-gadget.sh"

# Tell NetworkManager to leave usb0 unmanaged so it doesn't break static 172.16.42.1
mkdir -p "$ROOTDIR/etc/NetworkManager/conf.d"
cat > "$ROOTDIR/etc/NetworkManager/conf.d/90-unmanaged-usb0.conf" <<'EOF'
[keyfile]
unmanaged-devices=interface-name:usb0
EOF

# 4b. PCHM30 Hardware Bring-up Script (Firmware, Remoteproc, Touch, GPU, Wi-Fi, Dual-Speaker Audio, Safety Guards)
cat > "$ROOTDIR/usr/local/sbin/pchm30-hw-bringup.sh" <<'EOF'
#!/usr/bin/env bash
set -u
LOG=/run/pchm30-hw-bringup.log
exec > >(tee -a "$LOG" > /dev/kmsg 2>/dev/null || cat >> "$LOG") 2>&1
echo "[pchm30-hw] Starting hardware bring-up on $(uname -r)"

# 1. Core SM6125 safety & smoothness guards (proven on 6.12.121 v53)
echo pchm30_no_deep_sleep > /sys/power/wake_lock 2>/dev/null || true
echo on > /sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/4804000.ufshc/spm_lvl 2>/dev/null || true
echo 0 > /sys/devices/platform/soc/4804000.ufshc/rpm_lvl 2>/dev/null || true
for irq in $(grep -E "4a88000\.spi" /proc/interrupts 2>/dev/null | awk -F: '{print $1}' | tr -d ' '); do
    [ -w "/proc/irq/$irq/smp_affinity_list" ] && echo 4 > "/proc/irq/$irq/smp_affinity_list" 2>/dev/null || true
done

# Helper to resolve UFS partition by PARTNAME with fallback
find_part() {
    local pname="$1" fallback="$2"
    if [ -b "/dev/disk/by-partlabel/$pname" ]; then
        echo "/dev/disk/by-partlabel/$pname"; return 0
    fi
    for p in /sys/block/sd*/sd*/uevent; do
        [ -f "$p" ] || continue
        if grep -q "^PARTNAME=${pname}$" "$p" 2>/dev/null; then
            local dn
            dn=$(grep '^DEVNAME=' "$p" | cut -d= -f2)
            [ -b "/dev/$dn" ] && echo "/dev/$dn" && return 0
        fi
    done
    [ -b "$fallback" ] && echo "$fallback" && return 0
    return 1
}

# 2. Mount read-only Android vendor/modem/bluetooth firmware partitions
MODEM_DEV=$(find_part modem /dev/sde4 || true)
VENDOR_DEV=$(find_part vendor /dev/sde16 || true)
BT_DEV=$(find_part bluetooth /dev/sde5 || true)

[ -n "$MODEM_DEV" ] && ! mountpoint -q /mnt/android-modem && mount -t vfat -o ro "$MODEM_DEV" /mnt/android-modem || true
[ -n "$VENDOR_DEV" ] && ! mountpoint -q /mnt/android-vendor && mount -t ext4 -o ro "$VENDOR_DEV" /mnt/android-vendor || true
[ -n "$BT_DEV" ] && ! mountpoint -q /mnt/android-bt && mount -t vfat -o ro "$BT_DEV" /mnt/android-bt || true

# 3. Populate /lib/firmware cleanly (GPU, ADSP, Modem, WCSS, BT, Wi-Fi board.bin, Touch)
FW=/usr/lib/firmware
mkdir -p "$FW/qcom" "$FW/qca" "$FW/ath10k/WCN3990/hw1.0" "$FW/tp/19021" /run/rmtfs_ro /var/lib/tqftpserv

if [ -d /mnt/android-modem/image ]; then
    ln -sf /mnt/android-modem/image/* "$FW/" 2>/dev/null || true
    if [ -f /mnt/android-modem/image/bdwlan.bin ]; then
        ln -sf /mnt/android-modem/image/bdwlan.bin "$FW/ath10k/WCN3990/hw1.0/board.bin"
    fi
fi
if [ -d /mnt/android-vendor/firmware ]; then
    ln -sf /mnt/android-vendor/firmware/* "$FW/qcom/" 2>/dev/null || true
    ln -sf /mnt/android-vendor/firmware/* "$FW/" 2>/dev/null || true
fi
if [ -d /mnt/android-bt/image ]; then
    ln -sf /mnt/android-bt/image/* "$FW/qca/" 2>/dev/null || true
fi

# 4. Copy EFS partitions to pure-RAM /run/rmtfs_ro (NEVER write to real EFS!)
for pair in "modemst1:/dev/sdf4" "modemst2:/dev/sdf5" "fsg:/dev/sdf10" "fsc:/dev/sdf11"; do
    pn="${pair%%:*}"; fb="${pair##*:}"
    pdev=$(find_part "$pn" "$fb" || true)
    if [ -n "$pdev" ] && [ ! -s "/run/rmtfs_ro/$pn" ]; then
        dd if="$pdev" of="/run/rmtfs_ro/$pn" bs=1M 2>/dev/null || true
    fi
done

# 5. Start QCOM QRTR helper daemons safely (read-only EFS)
PDM=$(command -v pd-mapper || true)
TQF=$(command -v tqftpserv || true)
RMT=$(command -v rmtfs || true)
if [ -n "$PDM" ] && ! pgrep -x pd-mapper >/dev/null 2>&1; then
    nohup "$PDM" >/run/pd-mapper.log 2>&1 </dev/null &
fi
if [ -n "$TQF" ] && ! pgrep -x tqftpserv >/dev/null 2>&1; then
    nohup "$TQF" >/run/tqftpserv.log 2>&1 </dev/null &
fi
if [ -n "$RMT" ] && ! pgrep -x rmtfs >/dev/null 2>&1; then
    nohup "$RMT" -r -P -o /run/rmtfs_ro >/run/rmtfs.log 2>&1 </dev/null &
fi
sleep 1

# 6. Boot remoteprocs (ADSP + Modem/WCSS, skip unused CDSP to save power)
for r in /sys/class/remoteproc/remoteproc*; do
    [ -d "$r" ] || continue
    rname=$(cat "$r/name" 2>/dev/null || true)
    [ "$rname" = "cdsp" ] && continue
    st=$(cat "$r/state" 2>/dev/null || true)
    if [ "$st" = "offline" ]; then
        echo "[pchm30-hw] Booting remoteproc $r ($rname)"
        echo start > "$r/state" 2>/dev/null || true
    fi
done

# 7. Detect MSM DRM card (avoid simpledrm card0 black screen in wlroots/phoc!)
MSM_CARD=""
for i in $(seq 1 30); do
    for c in /sys/class/drm/card[0-9]; do
        [ -e "$c/device/driver" ] || continue
        drv=$(basename "$(readlink -f "$c/device/driver")" 2>/dev/null || true)
        if [ "$drv" = "msm" ] || [ "$drv" = "msm_drm" ]; then
            MSM_CARD="/dev/dri/$(basename "$c")"
            break
        fi
    done
    [ -n "$MSM_CARD" ] && break
    sleep 0.2
done
[ -z "$MSM_CARD" ] && MSM_CARD="/dev/dri/card0"
cat > /run/pchm30-drm.env <<ENV
WLR_DRM_DEVICES=$MSM_CARD
TU_DEBUG=gmem,noubwc
FD_MESA_DEBUG=noubwc
ENV
echo "[pchm30-hw] Selected DRM device: $MSM_CARD"

# Set comfortable backlight brightness (~80%)
for bl in /sys/class/backlight/*/brightness; do
    [ -w "$bl" ] && echo 1700 > "$bl" 2>/dev/null || true
done

# 8. Background watcher for NT36525B touch firmware load + ALSA QDSP6 soundcard bring-up
(
    # Load NT36525B touch firmware once DSI panel is active (and retry if needed)
    for t in $(seq 1 30); do
        if grep -q 'enabled=1' /sys/bus/mipi-dsi/devices/5e94000.dsi.0/panel_diag 2>/dev/null; then
            break
        fi
        sleep 0.5
    done
    sleep 1
    echo on > /sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control 2>/dev/null || true
    if [ -w /sys/bus/spi/devices/spi0.0/load_fw ]; then
        echo 1 > /sys/bus/spi/devices/spi0.0/load_fw 2>/dev/null || true
        echo "[pchm30-hw] Triggered NT36525B touch firmware load"
    fi

    # Probe ALSA QDSP6 codecs once ADSP apr_audio_svc announces clocks
    for a in $(seq 1 25); do
        [ -e /dev/snd/pcmC0D0p ] && break
        if [ -d /sys/bus/rpmsg/devices/ab00000.remoteproc:glink-edge.apr_audio_svc.-1.-1 ]; then
            echo a4a0000.codec > /sys/bus/platform/drivers_probe 2>/dev/null || true
            echo a440000.codec > /sys/bus/platform/drivers_probe 2>/dev/null || true
            echo a460000.codec > /sys/bus/platform/drivers_probe 2>/dev/null || true
            echo sound > /sys/bus/platform/drivers_probe 2>/dev/null || true
            sleep 1
            [ -e /dev/snd/pcmC0D0p ] && break
        fi
        sleep 1
    done

    if [ -e /dev/snd/pcmC0D0p ]; then
        echo "[pchm30-hw] Initializing Stereo Dual-AW87339 Speaker & Internal Mic ALSA mixers"
        amixer -c 0 sset 'RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia1' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX_MACRO RX0 MUX' 'AIF1_PB' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX_MACRO RX1 MUX' 'AIF1_PB' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX INT0_1 MIX1 INP0' 'RX0' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX INT0 DEM MUX' 'CLSH_DSM_OUT' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX INT0_1 INTERP' 'RX INT0_1 MIX1' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX HPH Mode' 'CLS_AB' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX INT2_1 MIX1 INP0' 'RX1' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX INT2_1 INTERP' 'RX INT2_1 MIX1' >/dev/null 2>&1 || true
        amixer -c 0 sset 'RDAC3_MUX' 'RX1' >/dev/null 2>&1 || true
        amixer -c 0 sset 'EAR_RDAC Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'AUX_RDAC Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'LO Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX_EAR Mode Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'EAR_PA Volume' 18 >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX_RX0 Digital Volume' 82 >/dev/null 2>&1 || true
        amixer -c 0 sset 'RX_RX2 Digital Volume' 82 >/dev/null 2>&1 || true
        amixer -c 0 sset 'SpkrTop Mode' 'KSPK' >/dev/null 2>&1 || true
        amixer -c 0 sset 'SpkrBot Mode' 'KSPK' >/dev/null 2>&1 || true
        # Internal mic
        amixer -c 0 sset 'MultiMedia3 Mixer TX_CODEC_DMA_TX_3' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'TX_AIF1_CAP Mixer DEC0' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'TX DEC0 MUX' 'SWR_MIC' >/dev/null 2>&1 || true
        amixer -c 0 sset 'TX_DEC0 Volume' 90 >/dev/null 2>&1 || true
        amixer -c 0 sset 'TX SMIC MUX0' 'ADC0' >/dev/null 2>&1 || true
        amixer -c 0 sset 'ADC1_MIXER Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'ADC1 Switch' 1 >/dev/null 2>&1 || true
        amixer -c 0 sset 'ADC1 Volume' 12 >/dev/null 2>&1 || true
        echo "[pchm30-hw] ALSA card0 ready!"
    fi
) >/run/pchm30-hw-late.log 2>&1 </dev/null &
EOF
chmod 0755 "$ROOTDIR/usr/local/sbin/pchm30-hw-bringup.sh"

# 4c. Systemd units
cat > "$ROOTDIR/etc/systemd/system/pchm30-usb-gadget.service" <<'EOF'
[Unit]
Description=PCHM30 USB RNDIS Gadget Networking (172.16.42.1)
DefaultDependencies=no
After=local-fs.target systemd-udevd.service
Before=ssh.service network.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/pchm30-usb-gadget.sh

[Install]
WantedBy=multi-user.target
EOF

cat > "$ROOTDIR/etc/systemd/system/pchm30-hw-bringup.service" <<'EOF'
[Unit]
Description=PCHM30 Mainline 6.12 Firmware, Remoteproc, Touch, GPU & Audio Bring-up
After=local-fs.target systemd-udevd.service
Before=phosh.service NetworkManager.service bluetooth.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/pchm30-hw-bringup.sh

[Install]
WantedBy=multi-user.target
EOF

# 4d. Phosh display scaling (720x1600 -> 2x HiDPI = 360x800 crisp smartphone layout) & drop-in
mkdir -p "$ROOTDIR/etc/phosh" "$ROOTDIR/etc/systemd/system/phosh.service.d"
cat > "$ROOTDIR/etc/phosh/phoc.ini" <<'EOF'
[output:DSI-1]
scale = 2
EOF

cat > "$ROOTDIR/etc/systemd/system/phosh.service.d/90-pchm30.conf" <<'EOF'
[Unit]
After=pchm30-hw-bringup.service systemd-user-sessions.service

[Service]
User=debian
EnvironmentFile=-/run/pchm30-drm.env
Environment=TU_DEBUG=gmem,noubwc
Environment=FD_MESA_DEBUG=noubwc
Environment=LANG=zh_CN.UTF-8
EOF

# Adjust phosh.service user & PAM cleanly inside chroot, disable upstream rmtfs/pd-mapper/tqftpserv (managed safely in RAM by pchm30-hw-bringup), mask broken S3 sleep
chroot "$ROOTDIR" /bin/bash -euxo pipefail -c '
    # Replace default debian/phosh user if hardcoded to 1000 in phosh.service
    if [ -f /usr/lib/systemd/system/phosh.service ]; then
        cat /usr/lib/systemd/system/phosh.service
    fi
    systemctl enable pchm30-usb-gadget.service
    systemctl enable pchm30-hw-bringup.service
    systemctl enable ssh.service
    systemctl enable NetworkManager.service
    systemctl enable bluetooth.service
    systemctl enable phosh.service || true

    # Disable upstream QCOM units so rmtfs NEVER writes to real modemst1/modemst2 EFS!
    systemctl mask rmtfs.service pd-mapper.service tqftpserv.service 2>/dev/null || true

    # Mask broken SM6125 deep-sleep targets (screen still turns off cleanly via Wayland/DRM DPMS!)
    systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target 2>/dev/null || true
    systemctl set-default graphical.target
'

rm -f "$ROOTDIR/usr/sbin/policy-rc.d"
df -h "$ROOTDIR"
sync
echo "=== Debian 13 (Trixie) ARM64 rootfs build COMPLETE ==="
