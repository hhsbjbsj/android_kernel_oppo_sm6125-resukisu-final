<#
.SYNOPSIS
    PCHM30 (OPPO A11/A11x, SM6125/Trinket) Linux 4.19 Porting - Phase 0 Hardware Snapshot Collector
.DESCRIPTION
    Safely collects read-only hardware, device-tree, reserved-memory (ramoops/pstore),
    partition, mount/filesystem, and peripheral identification data from a running PCHM30 device via ADB.
    Never modifies any partition or system file on the device.
#>

[CmdletBinding()]
param(
    [string]$AdbPath = "",
    [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
if (-not $OutDir) {
    $scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
    $OutDir = Join-Path (Split-Path -Parent $scriptDir) "device_snapshot"
}

function Resolve-Adb {
    param([string]$Requested)
    if ($Requested -and (Test-Path $Requested)) { return $Requested }
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    if (Test-Path "E:\platform-tools\adb.exe") { return "E:\platform-tools\adb.exe" }
    throw "adb.exe not found. Pass -AdbPath <path-to-adb.exe> or add platform-tools to PATH."
}

$adb = Resolve-Adb -Requested $AdbPath
Write-Host "[INFO] Using ADB: $adb"

$devLines = @(& $adb devices | Where-Object { $_ -match "\tdevice$" })
if ($devLines.Count -eq 0) {
    Write-Host "[ERROR] No authorized ADB device detected. Check USB debugging and run '$adb devices'." -ForegroundColor Red
    exit 1
}
Write-Host "[PASS] Connected device: $($devLines[0])" -ForegroundColor Green

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

function Invoke-AdbRaw {
    param([string[]]$Arguments)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $res = & $adb @Arguments 2>&1
        return @($res | ForEach-Object { $_.ToString() })
    } finally {
        $ErrorActionPreference = $prev
    }
}

# Detect root method: direct uid=0 (adb root), su, or KernelSU/BakaSU su
$rootMode = "none"
$idOut = (Invoke-AdbRaw -Arguments @("shell", "id")) -join "`n"
if ($idOut -match "uid=0\(") {
    $rootMode = "direct"
} else {
    foreach ($suBin in @("su", "/system/bin/su", "/debug_ramdisk/su", "/data/adb/ksu/bin/su")) {
        $t = (Invoke-AdbRaw -Arguments @("shell", "$suBin -c id")) -join "`n"
        if ($t -match "uid=0\(") {
            $rootMode = $suBin
            break
        }
    }
}
if ($rootMode -eq "none") {
    # Try adb root (works on userdebug custom ROMs like LOS24 / DerpFest / PixelOS)
    $ar = (Invoke-AdbRaw -Arguments @("root")) -join "`n"
    if ($ar -match "restarting adbd as root|already running as root") {
        Start-Sleep -Seconds 2
        $idOut2 = (Invoke-AdbRaw -Arguments @("shell", "id")) -join "`n"
        if ($idOut2 -match "uid=0\(") { $rootMode = "direct" }
    }
}

$hasRoot = ($rootMode -ne "none")
if ($hasRoot) {
    Write-Host "[PASS] Root shell available (mode: $rootMode). Full hardware & DT dump enabled." -ForegroundColor Green
} else {
    Write-Host "[WARN] Root shell not available. Running non-root fallback; grant Shell root in KSU/BakaSU Manager for dmesg/DT tarball." -ForegroundColor Yellow
}

function Save-AdbShell {
    param(
        [string]$FileName,
        [string]$ShellCmd,
        [switch]$UseRoot
    )
    $target = Join-Path $OutDir $FileName
    if ($UseRoot -and $rootMode -ne "direct" -and $rootMode -ne "none") {
        $escaped = $ShellCmd -replace '"', '\"'
        $output = Invoke-AdbRaw -Arguments @("shell", "$rootMode -c `"$escaped`"")
    } else {
        $output = Invoke-AdbRaw -Arguments @("shell", $ShellCmd)
    }
    $output | Out-File -FilePath $target -Encoding utf8
    Write-Host "[SAVED] $FileName ($($output.Count) lines)"
}

# 1. Core identity & kernel metadata
Save-AdbShell -FileName "01_identity.txt" -ShellCmd 'echo "=== uname ==="; uname -a; echo "=== cmdline ==="; cat /proc/cmdline; echo "=== props ==="; getprop | grep -E "ro\.product\.|ro\.build\.version|ro\.board\.platform|ro\.boot\.|ro\.hardware|oppo|oplus|prjname"'

# 2. OPPO project & hardware version nodes
Save-AdbShell -FileName "02_oppo_version.txt" -UseRoot:$hasRoot -ShellCmd 'for d in /proc/oppoVersion /proc/oplusVersion /proc/devinfo; do if [ -d "$d" ]; then echo "=== $d ==="; for f in "$d"/*; do [ -r "$f" ] && printf "%s: %s\n" "$(basename "$f")" "$(tr "\0" " " < "$f" 2>/dev/null)"; done; fi; done'

# 3. Mounts, fstab, filesystem types (critical for EROFS/F2FS/EXT4 Phase 2 boot)
Save-AdbShell -FileName "03_mounts_and_fstab.txt" -UseRoot:$hasRoot -ShellCmd 'echo "=== mount ==="; mount; echo "=== fstab files ==="; for f in /vendor/etc/fstab* /odm/etc/fstab* /system/etc/fstab*; do if [ -r "$f" ]; then echo "--- $f ---"; cat "$f"; fi; done'

# 4. Device-tree root identity & reserved-memory (ramoops/pstore addresses!)
Save-AdbShell -FileName "04_dt_identity_and_reserved_mem.txt" -UseRoot:$hasRoot -ShellCmd 'DT=/sys/firmware/devicetree/base; echo "=== DT ROOT ==="; for n in model compatible oppo,dtsi_no qcom,msm-id qcom,board-id; do if [ -r "$DT/$n" ]; then printf "%s: " "$n"; od -An -tx4 "$DT/$n" 2>/dev/null; tr "\0" " " < "$DT/$n" 2>/dev/null; echo ""; fi; done; echo "=== RESERVED MEMORY NODES ==="; ls -la "$DT/reserved-memory" 2>/dev/null; for r in "$DT/reserved-memory"/*; do if [ -d "$r" ]; then echo "--- $(basename "$r") ---"; [ -r "$r/compatible" ] && printf "compatible: %s\n" "$(tr "\0" " " < "$r/compatible")"; [ -r "$r/reg" ] && { printf "reg (hex32): "; od -An -tx4 "$r/reg"; }; [ -r "$r/size" ] && { printf "size (hex32): "; od -An -tx4 "$r/size"; }; fi; done; echo "=== /proc/iomem (System RAM / pstore / ramoops) ==="; grep -iE "ram|ramoops|pstore|pil|modem|adsp|cdsp|venus|wlan" /proc/iomem 2>/dev/null || true'

# 5. pstore check
Save-AdbShell -FileName "05_pstore_status.txt" -UseRoot:$hasRoot -ShellCmd 'echo "=== /sys/fs/pstore ==="; ls -la /sys/fs/pstore 2>/dev/null || echo "pstore dir missing"; echo "=== ramoops sysfs ==="; ls -la /sys/module/ramoops/parameters 2>/dev/null; for f in /sys/module/ramoops/parameters/*; do [ -r "$f" ] && printf "%s=%s\n" "$(basename "$f")" "$(cat "$f")"; done'

# 6. Boot/DTBO/VBMeta partition map (read-only)
Save-AdbShell -FileName "06_partitions_by_name.txt" -UseRoot:$hasRoot -ShellCmd 'ls -la /dev/block/bootdevice/by-name/ 2>/dev/null || ls -la /dev/block/by-name/ 2>/dev/null'

# 7. Running kernel dmesg & hardware auto-summary
if ($hasRoot) {
    Save-AdbShell -FileName "07_dmesg_full.txt" -UseRoot -ShellCmd 'dmesg'
    Save-AdbShell -FileName "08_hardware_summary.txt" -UseRoot -ShellCmd 'echo "=== DISPLAY / DSI PANEL ==="; dmesg | grep -iE "dsi_panel|mdss|sde|lcdb|wled|panel" | head -n 80; echo "=== TOUCHSCREEN (TDDI) ==="; dmesg | grep -iE "touchpanel|novatek|nt36|ilitek|ili98|tp_fw|focal" | head -n 80; echo "=== AUDIO (ADSP / CODEC / PA) ==="; dmesg | grep -iE "wcd934|aw873|sia81|fsa4480|snd_soc|apr|q6core|adsp" | head -n 80; echo "=== CHARGER / FUEL GAUGE ==="; dmesg | grep -iE "oplus_chg|oppo_chg|smb5|smb1355|qpnp-qg|battery|pm6125|pm8008" | head -n 80; echo "=== WLAN / BT ==="; dmesg | grep -iE "icnss|qcacld|wlan|wcn39|btpower" | head -n 80; echo "=== FINGERPRINT / CAMERA / SENSORS ==="; dmesg | grep -iE "fingerprint|goodix|fpc|cam_req_mgr|cam_sensor|slpi|sensors" | head -n 80; echo "=== STORAGE / USB ==="; dmesg | grep -iE "sdhci|ufshcd|mmc0|dwc3|qusb" | head -n 60'
    Save-AdbShell -FileName "09_loaded_modules_and_fw.txt" -UseRoot -ShellCmd 'echo "=== lsmod ==="; lsmod 2>/dev/null || cat /proc/modules; echo "=== /vendor/firmware/tp ==="; find /vendor/firmware/tp /odm/firmware/tp -maxdepth 3 2>/dev/null || true; echo "=== /vendor/firmware/wlan ==="; find /vendor/firmware/wlan -maxdepth 3 2>/dev/null || true'

    # 8. Archive full running /sys/firmware/devicetree/base for exact 6.12 DTS diffing
    Write-Host "[INFO] Archiving /sys/firmware/devicetree/base on device..."
    if ($rootMode -eq "direct") {
        Invoke-AdbRaw -Arguments @("shell", "tar -czf /data/local/tmp/pchm30_dt_base.tar.gz -C /sys/firmware/devicetree base 2>/dev/null && chmod 644 /data/local/tmp/pchm30_dt_base.tar.gz") | Out-Null
    } else {
        Invoke-AdbRaw -Arguments @("shell", "$rootMode -c 'tar -czf /data/local/tmp/pchm30_dt_base.tar.gz -C /sys/firmware/devicetree base 2>/dev/null && chmod 644 /data/local/tmp/pchm30_dt_base.tar.gz'") | Out-Null
    }
    $dtTarLocal = Join-Path $OutDir "10_running_devicetree_base.tar.gz"
    Invoke-AdbRaw -Arguments @("pull", "/data/local/tmp/pchm30_dt_base.tar.gz", $dtTarLocal) | Out-Null
    Invoke-AdbRaw -Arguments @("shell", "rm -f /data/local/tmp/pchm30_dt_base.tar.gz") | Out-Null
    if (Test-Path $dtTarLocal) {
        $sz = (Get-Item $dtTarLocal).Length
        Write-Host "[SAVED] 10_running_devicetree_base.tar.gz ($sz bytes)" -ForegroundColor Green
    }
} else {
    Write-Host "[SKIP] Root-only dmesg and devicetree tarball skipped. Grant root to ADB shell and re-run for full capture." -ForegroundColor Yellow
}

Write-Host ""
Write-Host "==========================================================" -ForegroundColor Cyan
Write-Host " Phase 0 Snapshot Complete -> $OutDir" -ForegroundColor Cyan
Write-Host " Next: Check 04_dt_identity_and_reserved_mem.txt & 08_hardware_summary.txt" -ForegroundColor Cyan
Write-Host " Backup stock boot/dtbo before Phase 2 fastboot tests!" -ForegroundColor Yellow
Write-Host "==========================================================" -ForegroundColor Cyan
