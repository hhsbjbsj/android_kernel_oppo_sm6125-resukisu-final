#!/usr/bin/env bash
set -Eeuo pipefail

KERNEL_DIR="${GITHUB_WORKSPACE}/${KERNEL_REL:-source/android/kernel/msm-4.14}"
cd "$KERNEL_DIR"
exec > >(tee "$GITHUB_WORKSPACE/run152-config-masmas-ksu.log") 2>&1

echo '===== Configure MasMasBertelur/KernelSU (ARM64 branch-link + LSM + SUSFS 2.4.0) ====='
test -f "$OUT_DIR/.config"
test -x scripts/config

./scripts/config --file "$OUT_DIR/.config" \
  -e KSU \
  -e KSU_HACK_ARM64_BRANCH_LINK \
  -d KSU_TAMPER_SYSCALL_TABLE \
  -e KSU_LSM_SECURITY_HOOKS \
  -e KSU_FEATURE_ADBROOT \
  -e KSU_SHELL_HAS_SU_ALWAYS \
  -e KSU_SUSFS \
  -e KSU_SUSFS_SUS_PATH \
  -e KSU_SUSFS_SUS_MOUNT \
  -e KSU_SUSFS_SUS_KSTAT \
  -e KSU_SUSFS_SPOOF_UNAME \
  -e KSU_SUSFS_ENABLE_LOG \
  -e KSU_SUSFS_HIDE_KSU_SUSFS_SYMBOLS \
  -e KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG \
  -e KSU_SUSFS_OPEN_REDIRECT \
  -e KSU_SUSFS_SUS_MAP \
  -e KSU_SUSFS_PRIORITY_UID_FILTER \
  -d KPM \
  -d KSU_DEBUG

unset LLVM LLVM_IAS KBUILD_COMPILER_STRING
make O="$OUT_DIR" ARCH=arm64 LOCALVERSION=+ \
  CC="${CC:-}" REAL_CC="${REAL_CC:-}" LD="${LD:-}" \
  CROSS_COMPILE="${CROSS_COMPILE:-}" \
  CROSS_COMPILE_ARM32="${CROSS_COMPILE_ARM32:-}" \
  CLANG_TRIPLE="${CLANG_TRIPLE:-}" olddefconfig || make O="$OUT_DIR" ARCH=arm64 olddefconfig

for opt in \
  CONFIG_KSU \
  CONFIG_KSU_HACK_ARM64_BRANCH_LINK \
  CONFIG_KSU_LSM_SECURITY_HOOKS \
  CONFIG_KSU_FEATURE_ADBROOT \
  CONFIG_KSU_SHELL_HAS_SU_ALWAYS \
  CONFIG_KSU_SUSFS \
  CONFIG_KSU_SUSFS_PRIORITY_UID_FILTER; do
  grep -Fxq "${opt}=y" "$OUT_DIR/.config" || {
    echo "[FATAL] ${opt}=y missing after olddefconfig" >&2
    grep -E "^#? ?${opt}" "$OUT_DIR/.config" || true
    exit 1
  }
done

! grep -q '^CONFIG_KSU_TAMPER_SYSCALL_TABLE=y$' "$OUT_DIR/.config"
! grep -q '^CONFIG_KPM=y$' "$OUT_DIR/.config"

{
  echo 'ksu_flavor=MasMasBertelur-KernelSU'
  echo 'hook_mode=arm64_branch_link+lsm_hooks_list'
  echo 'kpm=disabled'
  grep -E '^CONFIG_KSU' "$OUT_DIR/.config" || true
} | tee "$GITHUB_WORKSPACE/run152-masmas-config-proof.txt"

echo '[PASS] MasMasBertelur/KernelSU Kconfig verified'
