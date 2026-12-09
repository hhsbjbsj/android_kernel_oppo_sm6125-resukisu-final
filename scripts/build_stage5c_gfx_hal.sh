#!/usr/bin/env bash
set -euo pipefail

NDK="${ANDROID_NDK_LATEST_HOME:-${ANDROID_NDK_HOME:-}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  NDK="$(ls -d /usr/local/lib/android/sdk/ndk/* 2>/dev/null | sort -V | tail -n 1)"
fi
SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/usr/local/lib/android/sdk}}"
AIDL="$(ls "$SDK"/build-tools/*/aidl 2>/dev/null | sort -V | tail -n 1 || true)"
if [ -z "$AIDL" ] || [ ! -x "$AIDL" ]; then
  echo "FATAL: aidl binary not found under $SDK/build-tools"
  exit 1
fi
echo "Using NDK:  $NDK"
echo "Using AIDL: $AIDL"

TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
API=35
if [ ! -x "$TOOLCHAIN/aarch64-linux-android${API}-clang++" ]; then
  API="$(ls "$TOOLCHAIN"/aarch64-linux-android*-clang++ | sed 's/.*android\([0-9]*\)-clang++/\1/' | sort -n | tail -n 1)"
fi
echo "Using Android API: $API"

CXX64="$TOOLCHAIN/aarch64-linux-android${API}-clang++"
CC64="$TOOLCHAIN/aarch64-linux-android${API}-clang"
CXX32="$TOOLCHAIN/armv7a-linux-androideabi${API}-clang++"
CC32="$TOOLCHAIN/armv7a-linux-androideabi${API}-clang"
STRIP="$TOOLCHAIN/llvm-strip"

WORK="/tmp/stage5c_gfx_work"
rm -rf "$WORK"
mkdir -p "$WORK/aidl_root/android/hardware/common" \
         "$WORK/aidl_root/android/hardware/common/fmq" \
         "$WORK/aidl_root/android/hardware/camera/common" \
         "$WORK/aidl_root/android/hardware/camera/metadata" \
         "$WORK/aidl_root/android/hardware/camera/device" \
         "$WORK/aidl_root/android/hardware/camera/provider" \
         "$WORK/aidl_root/android/hardware/drm" \
         "$WORK/aidl_root/android/hardware/graphics/common" \
         "$WORK/aidl_root/android/hardware/graphics/allocator" \
         "$WORK/aidl_root/android/hardware/graphics/composer3" \
         "$WORK/aidl_root/android/hardware/soundtrigger3" \
         "$WORK/aidl_root/android/hardware/bluetooth" \
         "$WORK/aidl_root/android/media/soundtrigger" \
         "$WORK/aidl_root/android/media/audio/common" \
         "$WORK/aidl_gen/include" \
         "$WORK/aidl_gen/src" \
         "$WORK/aosp_inc/cutils" \
         "$WORK/aosp_inc/android/hardware/graphics/mapper/utils" \
         "$WORK/aosp_inc/android" \
         "$WORK/stub_lib" \
         out/stage5c_gfx_hal

fetch_tar() {
  local URL="$1"
  local DEST="$2"
  mkdir -p "$DEST"
  local tmp_tgz="/tmp/fetch_$$.tar.gz"
  curl -fsSL --retry 6 --retry-delay 3 --retry-all-errors "$URL" -o "$tmp_tgz"
  tar -xzf "$tmp_tgz" -C "$DEST"
  rm -f "$tmp_tgz"
  sleep 1
}

echo "=== 1. Fetching AOSP android16-release AIDL & stable-c IMapper + libbinder_ndk headers ==="
HW="https://android.googlesource.com/platform/hardware/interfaces/+archive/refs/heads/android16-release"
SYSHW="https://android.googlesource.com/platform/system/hardware/interfaces/+archive/refs/heads/android16-release"
FW="https://android.googlesource.com/platform/frameworks/native/+archive/refs/heads/android16-release"

fetch_tar "$HW/common/aidl/android/hardware/common.tar.gz" "$WORK/aidl_root/android/hardware/common"
fetch_tar "$HW/common/fmq/aidl/android/hardware/common/fmq.tar.gz" "$WORK/aidl_root/android/hardware/common/fmq"
fetch_tar "$HW/camera/common/aidl/android/hardware/camera/common.tar.gz" "$WORK/aidl_root/android/hardware/camera/common"
fetch_tar "$HW/camera/metadata/aidl/android/hardware/camera/metadata.tar.gz" "$WORK/aidl_root/android/hardware/camera/metadata"
fetch_tar "$HW/camera/device/aidl/android/hardware/camera/device.tar.gz" "$WORK/aidl_root/android/hardware/camera/device"
fetch_tar "$HW/camera/provider/aidl/android/hardware/camera/provider.tar.gz" "$WORK/aidl_root/android/hardware/camera/provider"
fetch_tar "$HW/drm/common/aidl/android/hardware/drm.tar.gz" "$WORK/aidl_root/android/hardware/drm"
fetch_tar "$HW/graphics/common/aidl/android/hardware/graphics/common.tar.gz" "$WORK/aidl_root/android/hardware/graphics/common"
fetch_tar "$HW/graphics/allocator/aidl/android/hardware/graphics/allocator.tar.gz" "$WORK/aidl_root/android/hardware/graphics/allocator"
fetch_tar "$HW/graphics/composer/aidl/android/hardware/graphics/composer3.tar.gz" "$WORK/aidl_root/android/hardware/graphics/composer3"
fetch_tar "$HW/soundtrigger/aidl/android/hardware/soundtrigger3.tar.gz" "$WORK/aidl_root/android/hardware/soundtrigger3"
fetch_tar "$HW/bluetooth/aidl/android/hardware/bluetooth.tar.gz" "$WORK/aidl_root/android/hardware/bluetooth"
fetch_tar "$SYSHW/media/aidl/android/media/soundtrigger.tar.gz" "$WORK/aidl_root/android/media/soundtrigger"
fetch_tar "$SYSHW/media/aidl/android/media/audio/common.tar.gz" "$WORK/aidl_root/android/media/audio/common"
fetch_tar "$HW/graphics/mapper/stable-c/include/android/hardware/graphics/mapper.tar.gz" "$WORK/aosp_inc/android/hardware/graphics/mapper"
fetch_tar "$HW/graphics/mapper/stable-c/implutils/include/android/hardware/graphics/mapper/utils.tar.gz" "$WORK/aosp_inc/android/hardware/graphics/mapper/utils"
fetch_tar "$FW/libs/binder/ndk/include_cpp/android.tar.gz" "$WORK/aosp_inc/android"
fetch_tar "$FW/libs/binder/ndk/include_platform/android.tar.gz" "$WORK/aosp_inc/android"

# Provide minimal cutils/native_handle.h compatible with AOSP IMapper.h
cat > "$WORK/aosp_inc/cutils/native_handle.h" <<'EOF'
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;
typedef const native_handle_t* buffer_handle_t;
#ifdef __cplusplus
}
#endif
EOF

echo "=== 2. Running AIDL compiler (--lang=ndk --stability=vintf) ==="
run_aidl_pkg() {
  local PKG_DIR="$1"
  local VER="$2"
  local FILES=()
  while IFS= read -r -d '' f; do
    FILES+=("$f")
  done < <(find "$PKG_DIR" -maxdepth 1 -name '*.aidl' -print0 | sort -z)
  if [ "${#FILES[@]}" -eq 0 ]; then
    echo "FATAL: no .aidl files in $PKG_DIR"
    exit 1
  fi
  "$AIDL" --lang=ndk --stability=vintf --structured --min_sdk_version="$API" \
    --version="$VER" \
    -h "$WORK/aidl_gen/include" \
    -o "$WORK/aidl_gen/src" \
    -I "$WORK/aidl_root" \
    "${FILES[@]}"
}

run_aidl_pkg "$WORK/aidl_root/android/hardware/common" 2
run_aidl_pkg "$WORK/aidl_root/android/hardware/common/fmq" 1
run_aidl_pkg "$WORK/aidl_root/android/hardware/camera/common" 1
run_aidl_pkg "$WORK/aidl_root/android/hardware/camera/metadata" 3
"$AIDL" --lang=ndk --stability=vintf --structured --min_sdk_version="$API" \
  --version=1 \
  -h "$WORK/aidl_gen/include" \
  -o "$WORK/aidl_gen/src" \
  -I "$WORK/aidl_root" \
  "$WORK/aidl_root/android/hardware/drm/HdcpLevel.aidl" \
  "$WORK/aidl_root/android/hardware/drm/HdcpLevels.aidl"
run_aidl_pkg "$WORK/aidl_root/android/hardware/graphics/common" 6
run_aidl_pkg "$WORK/aidl_root/android/hardware/camera/device" 3
run_aidl_pkg "$WORK/aidl_root/android/hardware/camera/provider" 3
run_aidl_pkg "$WORK/aidl_root/android/hardware/graphics/allocator" 2
run_aidl_pkg "$WORK/aidl_root/android/hardware/graphics/composer3" 4
run_aidl_pkg "$WORK/aidl_root/android/media/audio/common" 4
run_aidl_pkg "$WORK/aidl_root/android/media/soundtrigger" 3
run_aidl_pkg "$WORK/aidl_root/android/hardware/soundtrigger3" 3
run_aidl_pkg "$WORK/aidl_root/android/hardware/bluetooth" 1

echo "Generated AIDL headers: $(find "$WORK/aidl_gen/include" -name '*.h' | wc -l)"
echo "Generated AIDL sources: $(find "$WORK/aidl_gen/src" -name '*.cpp' | wc -l)"

echo "=== 3. Building static libdrm-2.4.124 (ARM64) ==="
git clone --depth=1 --branch libdrm-2.4.124 https://gitlab.freedesktop.org/mesa/drm.git "$WORK/libdrm"
cat > "$WORK/android-arm64.txt" <<EOF
[binaries]
c = ['${CC64}']
cpp = ['${CXX64}']
ar = '${TOOLCHAIN}/llvm-ar'
strip = '${STRIP}'
pkg-config = '/usr/bin/pkg-config'
[built-in options]
c_args = ['-fPIC']
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
EOF

meson setup "$WORK/libdrm-build" "$WORK/libdrm" \
  --cross-file "$WORK/android-arm64.txt" \
  --prefix="$WORK/drm_sysroot" \
  --libdir=lib \
  --buildtype=release \
  -Ddefault_library=static \
  -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled \
  -Dvmwgfx=disabled -Dfreedreno=enabled -Dfreedreno-kgsl=false \
  -Dvc4=disabled -Detnaviv=disabled -Dtegra=disabled -Dexynos=disabled \
  -Domap=disabled -Dcairo-tests=disabled -Dman-pages=disabled \
  -Dvalgrind=disabled -Dtests=false -Dinstall-test-programs=false
ninja -C "$WORK/libdrm-build" -j"$(nproc)" install

echo "=== 4. Creating full-symbol stub libbinder_ndk.so for ARM64 linking ==="
NDK_BINDER_SO="$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/${API}/libbinder_ndk.so"
python3 - "$NDK_BINDER_SO" "$WORK/stub_lib/binder_ndk_stub.c" <<'PYEOF'
import subprocess, sys
so_path, out_c = sys.argv[1], sys.argv[2]
out = subprocess.check_output(["readelf", "-Ws", "--wide", so_path], text=True)
syms = set()
for line in out.splitlines():
    parts = line.split()
    if len(parts) >= 8 and parts[3] == "FUNC" and parts[6] != "UND":
        name = parts[7].split("@")[0]
        if name.startswith(("AIBinder_", "AParcel_", "AStatus_", "AServiceManager_", "ABinderProcess_")):
            syms.add(name)
# Platform-only symbols verified present in device's /system/lib64/libbinder_ndk.so
extra = [
    "AServiceManager_addService",
    "AServiceManager_addServiceWithFlags",
    "AServiceManager_waitForService",
    "AServiceManager_checkService",
    "AServiceManager_getService",
    "AServiceManager_isDeclared",
    "ABinderProcess_setThreadPoolMaxThreadCount",
    "ABinderProcess_startThreadPool",
    "ABinderProcess_joinThreadPool",
    "ABinderProcess_isThreadPoolStarted",
    "ABinderProcess_disableBackgroundScheduling",
    "AIBinder_markVintfStability",
    "AIBinder_markSystemStability",
    "AIBinder_markCompilationUnitStability",
    "AIBinder_setMinSchedulerPolicy",
    "AIBinder_setInheritRt",
    "AIBinder_setRequestingSid",
    "AParcel_writeParcelFileDescriptor",
    "AParcel_readParcelFileDescriptor",
    "AParcel_marshal",
    "AParcel_unmarshal",
    "AParcel_appendFrom",
    "AParcel_getDataSize",
    "AParcel_setDataPosition",
    "AParcel_getDataPosition",
    "AIBinder_Class_setTransactionCodeToFunctionNameMap",
    "AIBinder_Class_disableInterfaceTokenHeader",
    "AIBinder_Class_markVintfStability",
]
syms.update(extra)
with open(out_c, "w") as f:
    for s in sorted(syms):
        f.write(f"void {s}(void) {{}}\n")
print(f"Generated stub_libbinder_ndk with {len(syms)} symbols")
PYEOF
"$CC64" -shared -fPIC -Wl,-soname,libbinder_ndk.so "$WORK/stub_lib/binder_ndk_stub.c" \
  -o "$WORK/stub_lib/libbinder_ndk.so"

COMMON_INC=(
  -I"$WORK/aidl_gen/include"
  -I"$WORK/aosp_inc"
  -I"$WORK/drm_sysroot/include"
  -I"$WORK/drm_sysroot/include/libdrm"
  -I"userspace/pchm30_drm_gfx"
)
COMMON_FLAGS=(
  -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations
  -D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
  -DANDROID_BASE_UNIQUE_FD_DISABLE_IMPLICIT_CONVERSION=1
)

echo "=== 5. Building mapper.pchm30.so (ARM64 + ARM32, pure C AIMapper V5) ==="
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -shared -fPIC -static-libstdc++ \
  -Wl,-soname,mapper.pchm30.so \
  userspace/pchm30_drm_gfx/mapper_pchm30.cpp -llog \
  -o out/stage5c_gfx_hal/mapper.pchm30.arm64.so
"$STRIP" --strip-unneeded out/stage5c_gfx_hal/mapper.pchm30.arm64.so

"$CXX32" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -shared -fPIC -static-libstdc++ \
  -Wl,-soname,mapper.pchm30.so \
  userspace/pchm30_drm_gfx/mapper_pchm30.cpp -llog \
  -o out/stage5c_gfx_hal/mapper.pchm30.arm32.so
"$STRIP" --strip-unneeded out/stage5c_gfx_hal/mapper.pchm30.arm32.so

echo "=== 6. Compiling generated AIDL NDK stubs (ARM64) ==="
mkdir -p "$WORK/aidl_obj"
AIDL_OBJS=()
while IFS= read -r -d '' cpp; do
  rel="${cpp#$WORK/aidl_gen/src/}"
  obj="$WORK/aidl_obj/${rel//\//_}.o"
  "$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -c "$cpp" -o "$obj" &
  AIDL_OBJS+=("$obj")
  if [ "$(jobs -r | wc -l)" -ge "$(nproc)" ]; then
    wait -n
  fi
done < <(find "$WORK/aidl_gen/src" -name '*.cpp' -print0)
wait
"$TOOLCHAIN/llvm-ar" rcs "$WORK/libaidl_gfx.a" "${AIDL_OBJS[@]}"
echo "Archived ${#AIDL_OBJS[@]} AIDL objects into libaidl_gfx.a"

echo "=== 7. Building pchm30_drm_allocator (ARM64 AIDL IAllocator V2) ==="
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -static-libstdc++ \
  userspace/pchm30_drm_gfx/allocator_service.cpp "$WORK/libaidl_gfx.a" \
  -L"$WORK/stub_lib" -lbinder_ndk -llog \
  -o out/stage5c_gfx_hal/pchm30_drm_allocator
"$STRIP" out/stage5c_gfx_hal/pchm30_drm_allocator

echo "=== 8. Building pchm30_drm_hwc3 (ARM64 AIDL IComposer3 V4 + DRM Atomic KMS) ==="
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -static-libstdc++ \
  userspace/pchm30_drm_gfx/hwc3_service.cpp "$WORK/libaidl_gfx.a" \
  "$WORK/drm_sysroot/lib/libdrm.a" \
  -L"$WORK/stub_lib" -lbinder_ndk -llog \
  -o out/stage5c_gfx_hal/pchm30_drm_hwc3
"$STRIP" out/stage5c_gfx_hal/pchm30_drm_hwc3

echo "=== 8b. Building pchm30_soft_soundtrigger (ARM64 AIDL ISoundTriggerHw V3 stub) ==="
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -static-libstdc++ \
  userspace/pchm30_drm_gfx/soundtrigger_stub.cpp "$WORK/libaidl_gfx.a" \
  -L"$WORK/stub_lib" -lbinder_ndk -llog \
  -o out/stage5c_gfx_hal/pchm30_soft_soundtrigger
"$STRIP" out/stage5c_gfx_hal/pchm30_soft_soundtrigger

echo "=== 8c. Building pchm30_bt_hci (ARM64 AIDL IBluetoothHci V1 -> Linux hci0) ==="
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" -static-libstdc++ \
  userspace/pchm30_drm_gfx/bt_hci_service.cpp "$WORK/libaidl_gfx.a" \
  -L"$WORK/stub_lib" -lbinder_ndk -llog \
  -o out/stage5c_gfx_hal/pchm30_bt_hci
"$STRIP" out/stage5c_gfx_hal/pchm30_bt_hci

echo "=== 8d. Building audio.primary.trinket.so (ARM32 + ARM64, ALSA/QDSP6 + static tinyalsa) ==="
mkdir -p "$WORK/audio_inc/hardware" "$WORK/audio_inc/system" "$WORK/audio_inc/cutils"
fetch_tar "https://android.googlesource.com/platform/hardware/libhardware/+archive/refs/tags/android-11.0.0_r48/include/hardware.tar.gz" "$WORK/audio_inc/hardware"
fetch_tar "https://android.googlesource.com/platform/system/media/+archive/refs/tags/android-11.0.0_r48/audio/include/system.tar.gz" "$WORK/audio_inc/system"
cat > "$WORK/audio_inc/cutils/bitops.h" <<'EOF'
#pragma once
static inline int popcount(unsigned int x) { return __builtin_popcount(x); }
static inline int popcountl(unsigned long x) { return __builtin_popcountl(x); }
static inline int popcountll(unsigned long long x) { return __builtin_popcountll(x); }
EOF
echo "#pragma once" > "$WORK/audio_inc/system/graphics.h"
echo "#pragma once" > "$WORK/audio_inc/cutils/properties.h"
mkdir -p "$WORK/tinyalsa"
fetch_tar "https://android.googlesource.com/platform/external/tinyalsa/+archive/refs/tags/android-11.0.0_r48.tar.gz" "$WORK/tinyalsa"

"$CC32" -O2 -fPIC -I"$WORK/tinyalsa/include" -c "$WORK/tinyalsa/pcm.c" -o "$WORK/tiny_pcm32.o"
"$CC32" -O2 -fPIC -I"$WORK/tinyalsa/include" -c "$WORK/tinyalsa/mixer.c" -o "$WORK/tiny_mixer32.o"
"$CXX32" -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations \
  -I"$WORK/audio_inc" -I"$WORK/aosp_inc" -I"$WORK/tinyalsa/include" \
  -shared -static-libstdc++ -Wl,-soname,audio.primary.trinket.so \
  userspace/pchm30_drm_gfx/audio_primary_pchm30.cpp "$WORK/tiny_pcm32.o" "$WORK/tiny_mixer32.o" \
  -llog -lm -o out/stage5c_gfx_hal/audio.primary.trinket.arm32.so
"$STRIP" --strip-unneeded out/stage5c_gfx_hal/audio.primary.trinket.arm32.so

"$CC64" -O2 -fPIC -I"$WORK/tinyalsa/include" -c "$WORK/tinyalsa/pcm.c" -o "$WORK/tiny_pcm64.o"
"$CC64" -O2 -fPIC -I"$WORK/tinyalsa/include" -c "$WORK/tinyalsa/mixer.c" -o "$WORK/tiny_mixer64.o"
"$CXX64" -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations \
  -I"$WORK/audio_inc" -I"$WORK/aosp_inc" -I"$WORK/tinyalsa/include" \
  -shared -static-libstdc++ -Wl,-soname,audio.primary.trinket.so \
  userspace/pchm30_drm_gfx/audio_primary_pchm30.cpp "$WORK/tiny_pcm64.o" "$WORK/tiny_mixer64.o" \
  -llog -lm -o out/stage5c_gfx_hal/audio.primary.trinket.arm64.so
"$STRIP" --strip-unneeded out/stage5c_gfx_hal/audio.primary.trinket.arm64.so

echo "=== 8e. Building pchm30_cam_test (ARM64 Media Controller + V4L2 MPLANE RAW10 capture) ==="
"$CXX64" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -static-libstdc++ \
  userspace/pchm30_drm_gfx/pchm30_cam_test.cpp -lm \
  -o out/stage5c_gfx_hal/pchm30_cam_test
"$STRIP" out/stage5c_gfx_hal/pchm30_cam_test

echo "=== 8f. Building pchm30_cam_provider (ARM64 AIDL ICameraProvider V3 + SoftISP + JPEG) ==="
mkdir -p "$WORK/cam_meta" "$WORK/cam_priv" "$WORK/cam_inc/cutils" "$WORK/cam_inc/log" "$WORK/cam_inc/stb"
fetch_tar "https://android.googlesource.com/platform/system/media/+archive/refs/heads/android16-release/camera.tar.gz" "$WORK/cam_meta"
fetch_tar "https://android.googlesource.com/platform/system/media/+archive/refs/heads/android16-release/private/camera/include.tar.gz" "$WORK/cam_priv"
curl -fsSL --retry 5 --retry-all-errors \
  "https://raw.githubusercontent.com/nothings/stb/master/stb_image_write.h" \
  -o "$WORK/cam_inc/stb/stb_image_write.h"
cat > "$WORK/cam_inc/cutils/compiler.h" <<'EOF'
#pragma once
#ifndef ANDROID_API
#define ANDROID_API __attribute__((visibility("default")))
#endif
EOF
cat > "$WORK/cam_inc/log/log.h" <<'EOF'
#pragma once
#include <android/log.h>
#ifndef LOG_TAG
#define LOG_TAG "camera_metadata"
#endif
#ifndef ALOGE
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#endif
#ifndef ALOGW
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#endif
#ifndef ALOGI
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#endif
#ifndef ALOGV
#define ALOGV(...) ((void)0)
#endif
#ifndef ALOGD
#define ALOGD(...) ((void)0)
#endif
#ifndef android_errorWriteLog
#define android_errorWriteLog(tag, subtag) ((void)0)
#endif
EOF
"$CC64" -O2 -fPIC -Wno-unused-parameter -Wno-sign-compare \
  -I"$WORK/cam_meta/include" -I"$WORK/cam_meta/src" -I"$WORK/cam_priv" -I"$WORK/cam_inc" \
  -c "$WORK/cam_meta/src/camera_metadata.c" -o "$WORK/camera_metadata.o"
"$CXX64" "${COMMON_FLAGS[@]}" "${COMMON_INC[@]}" \
  -I"$WORK/cam_meta/include" -I"$WORK/cam_priv" -I"$WORK/cam_inc" -I"$WORK/cam_inc/stb" \
  -Wno-missing-field-initializers -static-libstdc++ \
  userspace/pchm30_drm_gfx/cam_provider_service.cpp "$WORK/camera_metadata.o" "$WORK/libaidl_gfx.a" \
  -L"$WORK/stub_lib" -lbinder_ndk -llog -lm \
  -o out/stage5c_gfx_hal/pchm30_cam_provider
"$STRIP" out/stage5c_gfx_hal/pchm30_cam_provider

echo "=== 9. Verifying ELF dynamic dependencies ==="
for f in out/stage5c_gfx_hal/mapper.pchm30.arm64.so \
         out/stage5c_gfx_hal/mapper.pchm30.arm32.so \
         out/stage5c_gfx_hal/pchm30_drm_allocator \
         out/stage5c_gfx_hal/pchm30_drm_hwc3 \
         out/stage5c_gfx_hal/pchm30_soft_soundtrigger \
         out/stage5c_gfx_hal/pchm30_bt_hci \
         out/stage5c_gfx_hal/audio.primary.trinket.arm32.so \
         out/stage5c_gfx_hal/audio.primary.trinket.arm64.so; do
  echo "--- $f ---"
  file "$f"
  readelf -d "$f" | grep -E "NEEDED|SONAME" || true
done

sha256sum out/stage5c_gfx_hal/mapper.pchm30.arm64.so \
          out/stage5c_gfx_hal/mapper.pchm30.arm32.so \
          out/stage5c_gfx_hal/pchm30_drm_allocator \
          out/stage5c_gfx_hal/pchm30_drm_hwc3 \
          out/stage5c_gfx_hal/pchm30_soft_soundtrigger \
          out/stage5c_gfx_hal/pchm30_bt_hci \
          out/stage5c_gfx_hal/audio.primary.trinket.arm32.so \
          out/stage5c_gfx_hal/audio.primary.trinket.arm64.so > out/stage5c_gfx_hal/SHA256SUMS.txt
cat out/stage5c_gfx_hal/SHA256SUMS.txt
