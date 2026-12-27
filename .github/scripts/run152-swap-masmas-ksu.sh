#!/usr/bin/env bash
set -Eeuo pipefail

KERNEL_DIR="${GITHUB_WORKSPACE}/${KERNEL_REL:-source/android/kernel/msm-4.14}"
cd "$KERNEL_DIR"
exec > >(tee "$GITHUB_WORKSPACE/run152-swap-masmas-ksu.log") 2>&1

MASMAS_KSU_REPO="${MASMAS_KSU_REPO:-https://github.com/MasMasBertelur/KernelSU.git}"
MASMAS_KSU_COMMIT="${MASMAS_KSU_COMMIT:-5b9fd20d30f6a9e3158e0ba3b2c3c7114a76062a}"

echo "===== Swap KernelSU -> MasMasBertelur/KernelSU ($MASMAS_KSU_COMMIT) + SUSFS 2.4.0 ====="

rm -rf KernelSU
git clone --filter=blob:none --no-checkout "$MASMAS_KSU_REPO" KernelSU
git -C KernelSU fetch --depth=1 origin "$MASMAS_KSU_COMMIT"
git -C KernelSU checkout -q --detach "$MASMAS_KSU_COMMIT"
test "$(git -C KernelSU rev-parse HEAD)" = "$MASMAS_KSU_COMMIT"

ln -sfn ../KernelSU/kernel drivers/kernelsu
test -f KernelSU/kernel/Kconfig
test -f KernelSU/kernel/Makefile
test -f KernelSU/kernel/ksu.c
grep -Fq 'config KSU_HACK_ARM64_BRANCH_LINK' KernelSU/kernel/Kconfig
grep -Fq 'config KSU_SUSFS' KernelSU/kernel/Kconfig
grep -Fq 'config KSU_SUSFS_PRIORITY_UID_FILTER' KernelSU/kernel/Kconfig

python3 -u - <<'PY'
from pathlib import Path
import re

def remove_regex(path_str: str, patterns: list, label: str):
    p = Path(path_str)
    text = p.read_text(encoding='utf-8')
    total = 0
    for idx, pat in enumerate(patterns):
        text, n = re.subn(pat, '', text, flags=re.S | re.M)
        if n == 0:
            raise SystemExit(f'{label}: pattern #{idx} not found in {path_str}')
        total += n
    p.write_text(text, encoding='utf-8')
    print(f'{path_str}: stripped {total} legacy manual KSU hook block(s)', flush=True)

# 1. Strip legacy manual KSU hooks from the 7 kernel files (MasMasBertelur/KernelSU uses
#    CONFIG_KSU_HACK_ARM64_BRANCH_LINK + CONFIG_KSU_LSM_SECURITY_HOOKS dynamically).
#    Preserve ALL SUSFS kernel hooks (susfs_sus_kstat, susfs_spoof_uname, priority_uid_filter, etc.).

# drivers/input/input.c
remove_regex('drivers/input/input.c', [
    r'#ifdef CONFIG_KSU\nextern struct static_key_true ksu_is_input_hook_enabled;\nextern int ksu_handle_input_handle_event\([^\n]+\);\n#endif\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n\s*/\*[\s\S]*?ksu_handle_input_handle_event\(&type, &code, &value\);\n#endif\n+',
], 'input.c')

# fs/exec.c
remove_regex('fs/exec.c', [
    r'#ifdef CONFIG_KSU_SUSFS\nextern struct static_key_true ksu_su_compat_enabled;[\s\S]*?ksu_handle_execveat_sucompat\([\s\S]*?\);\n#endif\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n\s*if \(likely\(susfs_is_current_proc_(?:umounted|no_su)\(\)\)\)[\s\S]*?orig_flow:\n#endif\n',
], 'fs/exec.c')

# fs/open.c
remove_regex('fs/open.c', [
    r'#ifdef CONFIG_KSU_SUSFS\nextern struct static_key_true ksu_su_compat_enabled;[\s\S]*?ksu_handle_faccessat\([\s\S]*?\);\n#endif\n',
    r'#ifdef CONFIG_KSU_SUSFS\n\s*if \(likely\(susfs_is_current_proc_(?:umounted|no_su)\(\)\)\)[\s\S]*?orig_flow:\n#endif\n',
], 'fs/open.c')

# fs/read_write.c
remove_regex('fs/read_write.c', [
    r'#ifdef CONFIG_KSU\nextern struct static_key_true ksu_is_init_rc_hook_enabled;\nextern __attribute__\(\(cold\)\) int ksu_handle_sys_read\(unsigned int fd\);\n#endif\n',
    r'#ifdef CONFIG_KSU\n\tif \(static_branch_unlikely\(&ksu_is_init_rc_hook_enabled\)\)\n\t\tksu_handle_sys_read\(fd\);\n#endif\n',
], 'fs/read_write.c')

# fs/stat.c (keep CONFIG_KSU_SUSFS_SUS_KSTAT hooks untouched!)
remove_regex('fs/stat.c', [
    r'#ifdef CONFIG_KSU_SUSFS\nextern struct static_key_true ksu_is_init_rc_hook_enabled;\nextern void ksu_handle_vfs_fstat\(int fd, loff_t \*kstat_size_ptr\);\n#endif[^\n]*\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n\t\tif \(static_branch_unlikely\(&ksu_is_init_rc_hook_enabled\)\)\n\t\t\tksu_handle_vfs_fstat\(fd, &stat->size\);\n#endif[^\n]*\n+',
    r'#ifdef CONFIG_KSU_SUSFS\nextern struct static_key_true ksu_su_compat_enabled;[\s\S]*?ksu_handle_stat\([\s\S]*?\);\n#endif\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n\s*if \(likely\(susfs_is_current_proc_(?:umounted|no_su)\(\)\)\)[\s\S]*?orig_flow:\n#endif\n+',
], 'fs/stat.c')

# kernel/reboot.c (syscall_table_hook_arm64.c hooks sys_reboot -> ksu_handle_sys_reboot)
remove_regex('kernel/reboot.c', [
    r'#ifdef CONFIG_KSU_SUSFS\nextern int ksu_handle_sys_reboot\([^\n]+\);\n#endif\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n[\s\S]*?ksu_handle_sys_reboot\(magic1, magic2, cmd, &arg\);\n\s*\}\n#endif\n+',
], 'kernel/reboot.c')

# kernel/sys.c (keep susfs_spoof_uname + susfs_is_priority_uid_filtered + A17 uname untouched!)
remove_regex('kernel/sys.c', [
    r'#ifdef CONFIG_KSU\nextern int ksu_handle_setresuid\(uid_t ruid, uid_t euid, uid_t suid\);\n#endif\n+',
    r'#ifdef CONFIG_KSU_SUSFS\n\tif \(ksu_handle_setresuid\(ruid, euid, suid\)\) \{\n[^\n]*ksu_handle_setresuid[^\n]*\n\t\}\n#endif\n',
], 'kernel/sys.c')

# Verify zero residual legacy manual KSU hook references in those 7 files
for rel in (
    'drivers/input/input.c',
    'fs/exec.c',
    'fs/open.c',
    'fs/read_write.c',
    'fs/stat.c',
    'kernel/reboot.c',
    'kernel/sys.c',
):
    txt = Path(rel).read_text(encoding='utf-8')
    for bad in ('ksu_handle_', 'ksu_su_compat_enabled', 'ksu_is_init_rc_hook_enabled', 'ksu_is_input_hook_enabled'):
        if bad in txt:
            raise SystemExit(f'{rel}: leftover legacy hook reference {bad!r}')

# Verify SUSFS hooks in fs/stat.c and kernel/sys.c survived
stat_txt = Path('fs/stat.c').read_text(encoding='utf-8')
assert 'susfs_sus_kstat_spoof_generic_fillattr' in stat_txt, 'lost susfs_sus_kstat in fs/stat.c'
sys_txt = Path('kernel/sys.c').read_text(encoding='utf-8')
assert 'susfs_spoof_uname(&tmp);' in sys_txt, 'lost susfs_spoof_uname in kernel/sys.c'
assert 'susfs_is_priority_uid_filtered' in sys_txt, 'lost priority_uid_filter in kernel/sys.c'

# 2. Gate optional SUSFS selinux_hide helpers in KernelSU/kernel/selinux/sepolicy.c
#    (our 4.14 fs/susfs.c does not define susfs_add_sus_avd_allowed_by_type / susfs_add_sus_type)
sp_path = Path('KernelSU/kernel/selinux/sepolicy.c')
sp = sp_path.read_text(encoding='utf-8')
sp_reps = [
    (
        '#ifdef CONFIG_KSU_SUSFS\n'
        'extern int susfs_add_sus_avd_allowed_by_type(u32 s_type, u32 t_type, u32 c_type, u32 orig_avd_allowed);\n'
        'extern int susfs_add_sus_type(const char *secctx, u32 type_value);\n'
        '#endif // #ifdef CONFIG_KSU_SUSFS',
        '#if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)\n'
        'extern int susfs_add_sus_avd_allowed_by_type(u32 s_type, u32 t_type, u32 c_type, u32 orig_avd_allowed);\n'
        'extern int susfs_add_sus_type(const char *secctx, u32 type_value);\n'
        '#endif // #if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)',
    ),
    (
        '#ifdef CONFIG_KSU_SUSFS\n'
        '\t\tsusfs_add_sus_avd_allowed_by_type(src->value, tgt->value, cls->value, node->datum.u.data);\n'
        '#endif // #ifdef CONFIG_KSU_SUSFS',
        '#if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)\n'
        '\t\tsusfs_add_sus_avd_allowed_by_type(src->value, tgt->value, cls->value, node->datum.u.data);\n'
        '#endif // #if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)',
    ),
    (
        '#ifdef CONFIG_KSU_SUSFS\n'
        '\tsusfs_add_sus_type(type_name, type->value);\n'
        '#endif // #ifdef CONFIG_KSU_SUSFS',
        '#if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)\n'
        '\tsusfs_add_sus_type(type_name, type->value);\n'
        '#endif // #if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)',
    ),
]
for idx, (old_s, new_s) in enumerate(sp_reps):
    if old_s not in sp:
        raise SystemExit(f'sepolicy.c: expected SUSFS block #{idx} not found')
    sp = sp.replace(old_s, new_s, 1)
sp_path.write_text(sp, encoding='utf-8')
print('KernelSU/kernel/selinux/sepolicy.c: gated optional SUSFS selinux_hide calls', flush=True)

# 3. Register user custom manager signatures alongside built-in multi-manager support
apk_path = Path('KernelSU/kernel/manager/apk_sign.c')
apk = apk_path.read_text(encoding='utf-8')
anchor = '\t// Baka-SU/BakaSU\n\tif (check_v2_signature(path, 0x377, "d3469712b6214462764a1d8d3e5cbe1d6819a0b629791b9f4101867821f1df64"))\n\t\treturn KSU_MANAGER_BKSU;\n'
custom_sig = (
    '\t// Custom Manager (PCHM30 user keys)\n'
    '\tif (check_v2_signature(path, 0x039a, "366aa724f4ed84d589fb47077cee4dc6aac45c37c4a50a6e1eaed4446bb3bc03"))\n'
    '\t\treturn KSU_MANAGER_BKSU;\n'
    '\tif (check_v2_signature(path, 0x38b, "aaf4f7590df8e55068503e29c58f7e9d5699f0c72bd31a7561cc36c0d044af11"))\n'
    '\t\treturn KSU_MANAGER_BKSU;\n'
)
if anchor not in apk:
    raise SystemExit('apk_sign.c: BakaSU signature anchor not found')
if '0x039a' not in apk:
    apk = apk.replace(anchor, anchor + custom_sig, 1)
    apk_path.write_text(apk, encoding='utf-8')
    print('KernelSU/kernel/manager/apk_sign.c: added custom manager signatures (0x039a, 0x38b)', flush=True)
PY

{
  echo "masmas_ksu_repo=$MASMAS_KSU_REPO"
  echo "masmas_ksu_commit=$MASMAS_KSU_COMMIT"
  echo "hook_strategy=arm64_branch_link+lsm_hooks_list"
  echo "manual_hooks=stripped_for_hookless_embed"
  echo "susfs=enabled_v2.4.0_pchm30"
  echo "custom_managers=0x039a,0x38b"
} | tee "$GITHUB_WORKSPACE/run152-masmas-swap-proof.txt"

echo '[PASS] Swapped KernelSU to MasMasBertelur/KernelSU with SUSFS 2.4.0 preserved'
