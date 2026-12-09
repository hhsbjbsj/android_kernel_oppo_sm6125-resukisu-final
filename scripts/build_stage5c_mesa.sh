#!/usr/bin/env bash
set -euo pipefail

NDK="${ANDROID_NDK_LATEST_HOME:-${ANDROID_NDK_HOME:-}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  NDK="$(ls -d /usr/local/lib/android/sdk/ndk/* 2>/dev/null | sort -V | tail -n 1)"
fi
echo "Using NDK: $NDK"
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
API=35
if [ ! -x "$TOOLCHAIN/aarch64-linux-android${API}-clang" ]; then
  API="$(ls "$TOOLCHAIN"/aarch64-linux-android*-clang | sed 's/.*android\([0-9]*\)-clang/\1/' | sort -n | tail -n 1)"
fi
echo "Using Android API level: $API"

mkdir -p out/stage5c_mesa

echo "=== Patching Mesa Turnip to advertise Vulkan 1.3 by default on Adreno 610 (a610) ==="
sed -i 's/pdevice->info->a6xx\.has_hw_multiview || TU_DEBUG(NOCONFORM)/true/g' /tmp/mesa/src/freedreno/vulkan/tu_device.cc
grep -n -C 2 "props->apiVersion" /tmp/mesa/src/freedreno/vulkan/tu_device.cc || true

echo "=== Building pchm30_vk_probe (ARM64) ==="
"$TOOLCHAIN/aarch64-linux-android${API}-clang++" -std=c++20 -O2 -Wall -Wextra \
  -static-libstdc++ userspace/pchm30_vk_probe/main.cpp -ldl \
  -o out/stage5c_mesa/pchm30_vk_probe

build_arch() {
  local ARCH="$1"
  local TRIPLE="$2"
  local CPU_FAMILY="$3"
  local CPU="$4"
  local CROSS="/tmp/android-${ARCH}.txt"
  local SYSROOT="/tmp/sysroot-${ARCH}"
  local DRM_BDIR="/tmp/libdrm-build-${ARCH}"
  local MESA_BDIR="/tmp/mesa-build-${ARCH}"

  cat > "$CROSS" <<EOF
[binaries]
c = ['${TOOLCHAIN}/${TRIPLE}${API}-clang']
cpp = ['${TOOLCHAIN}/${TRIPLE}${API}-clang++', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments']
ar = '${TOOLCHAIN}/llvm-ar'
strip = '${TOOLCHAIN}/llvm-strip'
pkg-config = '/usr/bin/pkg-config'

[built-in options]
c_args = ['-fPIC', '-Wno-error=incompatible-function-pointer-types', '-Wno-error=int-conversion']
cpp_args = ['-fPIC', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-static-libstdc++']
c_link_args = ['-static-libstdc++']
cpp_link_args = ['-static-libstdc++']

[properties]
pkg_config_libdir = ['${SYSROOT}/lib/pkgconfig']

[host_machine]
system = 'android'
cpu_family = '${CPU_FAMILY}'
cpu = '${CPU}'
endian = 'little'
EOF

  echo "=== Building static libdrm (${ARCH}) ==="
  meson setup "$DRM_BDIR" /tmp/libdrm \
    --cross-file "$CROSS" \
    --prefix="$SYSROOT" \
    --libdir=lib \
    --buildtype=release \
    -Ddefault_library=static \
    -Dintel=disabled \
    -Dradeon=disabled \
    -Damdgpu=disabled \
    -Dnouveau=disabled \
    -Dvmwgfx=disabled \
    -Dfreedreno=enabled \
    -Dfreedreno-kgsl=false \
    -Dvc4=disabled \
    -Detnaviv=disabled \
    -Dtegra=disabled \
    -Dexynos=disabled \
    -Domap=disabled \
    -Dcairo-tests=disabled \
    -Dman-pages=disabled \
    -Dvalgrind=disabled \
    -Dtests=false \
    -Dinstall-test-programs=false
  ninja -C "$DRM_BDIR" -j"$(nproc)" install

  echo "=== Building Mesa Turnip (${ARCH}, Freedreno MSM KMD) ==="
  meson setup "$MESA_BDIR" /tmp/mesa \
    --cross-file "$CROSS" \
    --buildtype=release \
    -Dplatforms=android \
    -Dplatform-sdk-version="${API}" \
    -Dandroid-stub=true \
    -Dandroid-libbacktrace=disabled \
    -Dgallium-drivers= \
    -Dvulkan-drivers=freedreno \
    -Dfreedreno-kmds=msm \
    -Dglx=disabled \
    -Degl=disabled \
    -Dgles1=disabled \
    -Dgles2=disabled \
    -Dopengl=false \
    -Dllvm=disabled \
    -Dzstd=disabled

  ninja -C "$MESA_BDIR" -j"$(nproc)" src/freedreno/vulkan/libvulkan_freedreno.so
  cp "$MESA_BDIR/src/freedreno/vulkan/libvulkan_freedreno.so" "out/stage5c_mesa/vulkan.adreno.${ARCH}.so"
  "${TOOLCHAIN}/llvm-strip" --strip-unneeded "out/stage5c_mesa/vulkan.adreno.${ARCH}.so"
  patchelf --set-soname vulkan.adreno.so "out/stage5c_mesa/vulkan.adreno.${ARCH}.so"
  echo "=== ${ARCH} ELF dynamic deps ==="
  file "out/stage5c_mesa/vulkan.adreno.${ARCH}.so"
  readelf -d "out/stage5c_mesa/vulkan.adreno.${ARCH}.so" | grep -E "NEEDED|SONAME" || true
}

build_arch arm64 aarch64-linux-android aarch64 armv8
build_arch arm32 armv7a-linux-androideabi arm armv7a

sha256sum out/stage5c_mesa/vulkan.adreno.arm64.so \
          out/stage5c_mesa/vulkan.adreno.arm32.so \
          out/stage5c_mesa/pchm30_vk_probe > out/stage5c_mesa/SHA256SUMS.txt
cat out/stage5c_mesa/SHA256SUMS.txt
