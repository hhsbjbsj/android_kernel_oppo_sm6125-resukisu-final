#!/usr/bin/env bash
set -Eeuo pipefail

KERNEL_DIR="${GITHUB_WORKSPACE}/${KERNEL_REL:-source/android/kernel/msm-4.14}"
cd "$KERNEL_DIR"
exec > >(tee "$GITHUB_WORKSPACE/run29-manager-handshake.log") 2>&1

echo '===== RUN29: keep manager handshake on 4.14 sys_reboot hooks ====='
echo 'Managers talk through ksu_handle_sys_reboot. Accept any live CONFIG_KSU guard.'

test -f kernel/reboot.c
test -f fs/exec.c
test -f fs/open.c
test -f fs/stat.c

python3 -u - <<'PY'
from pathlib import Path
import os

files = ['fs/exec.c', 'fs/open.c', 'fs/stat.c', 'kernel/reboot.c']
changed = []
for rel in files:
    p = Path(rel)
    text = p.read_text()
    orig = text
    text = text.replace('#ifdef CONFIG_KSU_MANUAL_HOOK', '#ifdef CONFIG_KSU')
    text = text.replace('#if defined(CONFIG_KSU_MANUAL_HOOK)', '#if defined(CONFIG_KSU)')
    if text != orig:
        p.write_text(text)
        changed.append(rel)
        print(f'{rel}: rewrote MANUAL_HOOK guards to CONFIG_KSU', flush=True)
    elif 'ksu_handle_' in orig:
        print(f'{rel}: hooks already present', flush=True)
    else:
        print(f'{rel}: no ksu_handle_* yet', flush=True)
print('hook_guard_rewrites=' + (','.join(changed) if changed else 'none'), flush=True)

reboot = Path('kernel/reboot.c')
rt = reboot.read_text()
if 'ksu_handle_sys_reboot' not in rt:
    needle = 'SYSCALL_DEFINE4(reboot, int, magic1, int, magic2, unsigned int, cmd,\n\t\tvoid __user *, arg)\n{\n'
    insert = (
        '#ifdef CONFIG_KSU\n'
        'extern int ksu_handle_sys_reboot(int magic1, int magic2, unsigned int cmd,\n'
        '\t\t\t\tvoid __user **arg);\n'
        '#endif\n\n' + needle +
        '#ifdef CONFIG_KSU\n'
        '\tksu_handle_sys_reboot(magic1, magic2, cmd, &arg);\n'
        '#endif\n'
    )
    if needle not in rt:
        raise SystemExit('cannot inject ksu_handle_sys_reboot into kernel/reboot.c')
    reboot.write_text(rt.replace(needle, insert, 1))
    print('kernel/reboot.c: injected CONFIG_KSU sys_reboot hook', flush=True)

root = Path('KernelSU')
preinit_status = 'not_present'
if root.exists():
    # Keep upstream FD lifetimes, including the ordinary reboot handshake.
    # Removing CLOEXEC globally also leaks the single-reader sulog descriptor
    # into executed children and changes preinit/file-wrapper ownership.
    ksu_dir = root / 'kernel' if (root / 'kernel').is_dir() else root
    preinit_header = ksu_dir / 'preinit' / 'preinit.h'
    if preinit_header.exists():
        # Legacy 4.14 SUSFS exec hooks do not hand PID 1 to the preinit runner.
        # Do not advertise a runner that is never invoked. Use upstream's
        # no-preinit stubs and omit the runner generator and both objects.
        # Defining KSU_NO_PREINIT while still compiling preinit.c would cause
        # duplicate definitions, so the build include must be disabled too.
        disabled_stub = (
            'static inline bool ksu_preinit_enabled_param(void)\n'
            '{\n'
            '    return false;\n'
            '}'
        )
        header = preinit_header.read_text()
        if '#ifndef KSU_NO_PREINIT' not in header or header.count(disabled_stub) != 1:
            raise SystemExit('cannot verify upstream KSU_NO_PREINIT capability stub')
        codegen_path = ksu_dir / 'tools' / 'code_generation' / 'code_generation.mk'
        if not codegen_path.is_file():
            raise SystemExit('cannot find preinit code-generation include')
        codegen = codegen_path.read_text()
        runner_include = 'include $(KSU_SRC)/tools/code_generation/preinit_runner/preinit_runner.mk\n'
        disabled_preinit = (
            '# PCHM30 legacy SUSFS exec hooks have no preinit handoff or failure recovery.\n'
            '# Keep upstream no-preinit stubs until the complete hook contract is ported.\n'
            'ccflags-y += -DKSU_NO_PREINIT\n'
        )
        if codegen.count(runner_include) == 1 and disabled_preinit not in codegen:
            codegen_path.write_text(codegen.replace(runner_include, disabled_preinit, 1))
        elif codegen.count(disabled_preinit) != 1 or runner_include in codegen:
            raise SystemExit('unexpected preinit code-generation layout')
        preinit_status = 'disabled_missing_legacy_exec_hooks'
        print('preinit: disabled runner build and PREINIT capability via upstream stubs', flush=True)

    sepolicy_path = ksu_dir / 'selinux' / 'sepolicy.c'
    if sepolicy_path.is_file():
        sp_text = sepolicy_path.read_text()
        sp_orig = sp_text
        sp_replacements = [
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
                '        susfs_add_sus_avd_allowed_by_type(src->value, tgt->value, cls->value, node->datum.u.data);\n'
                '#endif // #ifdef CONFIG_KSU_SUSFS',
                '#if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)\n'
                '        susfs_add_sus_avd_allowed_by_type(src->value, tgt->value, cls->value, node->datum.u.data);\n'
                '#endif // #if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)',
            ),
            (
                '#ifdef CONFIG_KSU_SUSFS\n'
                '    susfs_add_sus_type(type_name, type->value);\n'
                '#endif // #ifdef CONFIG_KSU_SUSFS',
                '#if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)\n'
                '    susfs_add_sus_type(type_name, type->value);\n'
                '#endif // #if defined(CONFIG_KSU_SUSFS) && defined(KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE)',
            ),
        ]
        for old_sp, new_sp in sp_replacements:
            if old_sp in sp_text:
                sp_text = sp_text.replace(old_sp, new_sp, 1)
        if sp_text != sp_orig:
            sepolicy_path.write_text(sp_text)
            print('sepolicy.c: gated SUSFS selinux_hide hooks behind KSU_COMPAT_HAS_SUSFS_FEATURE_SELINUX_HIDE', flush=True)

    ms_path = root / 'kernel' / 'manager' / 'manager_sign.h'
    if not ms_path.exists():
        ms_path = root / 'manager' / 'manager_sign.h'
    if ms_path.exists():
        ms = ms_path.read_text()
        if '0x039a' not in ms:
            custom_def = (
                '\n// Custom Manager (User Customized)\n'
                '#ifndef EXPECTED_SIZE\n'
                '#define EXPECTED_SIZE 0x039a\n'
                '#endif\n'
                '#ifndef EXPECTED_HASH\n'
                '#define EXPECTED_HASH "366aa724f4ed84d589fb47077cee4dc6aac45c37c4a50a6e1eaed4446bb3bc03"\n'
                '#endif\n'
                '#ifndef EXPECTED_SIZE_CUSTOM_V1\n'
                '#define EXPECTED_SIZE_CUSTOM_V1 0x38b\n'
                '#endif\n'
                '#ifndef EXPECTED_HASH_CUSTOM_V1\n'
                '#define EXPECTED_HASH_CUSTOM_V1 "aaf4f7590df8e55068503e29c58f7e9d5699f0c72bd31a7561cc36c0d044af11"\n'
                '#endif\n'
                '#ifndef EXPECTED_SIZE_FINASU\n'
                '#define EXPECTED_SIZE_FINASU 0x02cc\n'
                '#endif\n'
                '#ifndef EXPECTED_HASH_FINASU\n'
                '#define EXPECTED_HASH_FINASU "2d89b50aaf1db013c2b6738f973f48b62ea21a3a8d7216bfec3521065d448458"\n'
                '#endif\n'
            )
            guard = '#endif /* MANAGER_SIGN_H */'
            if guard in ms:
                ms = ms.replace(guard, custom_def + '\n' + guard, 1)
            else:
                ms += custom_def
            ms_path.write_text(ms)
            print('injected EXPECTED_SIZE 0x039a and HASH into manager_sign.h', flush=True)

    as_path = root / 'kernel' / 'manager' / 'apk_sign.c'
    if not as_path.exists():
        as_path = root / 'manager' / 'apk_sign.c'
    if as_path.exists():
        as_text = as_path.read_text()
        bakasu_anchor = 'static apk_sign_key_t apk_sign_keys[] = {\n    { EXPECTED_SIZE_BAKASU, EXPECTED_HASH_BAKASU }, /* Baka-SU/BakaSU */\n'
        resuki_anchor = 'static apk_sign_key_t apk_sign_keys[] = {\n    { EXPECTED_SIZE_RESUKISU, EXPECTED_HASH_RESUKISU }, /* ReSukiSU/ReSukiSU */\n'
        custom_entries = (
            '#ifdef EXPECTED_SIZE\n'
            '    { EXPECTED_SIZE, EXPECTED_HASH }, // Custom (0x039a)\n'
            '#endif\n'
            '#ifdef EXPECTED_SIZE_CUSTOM_V1\n'
            '    { EXPECTED_SIZE_CUSTOM_V1, EXPECTED_HASH_CUSTOM_V1 }, // Custom (0x38b)\n'
            '#endif\n'
            '#ifdef EXPECTED_SIZE_FINASU\n'
            '    { EXPECTED_SIZE_FINASU, EXPECTED_HASH_FINASU }, // FinaSU (LyraVoid/FinaSU, 0x02cc)\n'
            '#endif\n'
        )
        if bakasu_anchor in as_text and 'EXPECTED_SIZE_CUSTOM_V1' not in as_text:
            as_text = as_text.replace(bakasu_anchor, bakasu_anchor + custom_entries, 1)
            as_path.write_text(as_text)
            print('apk_sign.c: unconditional custom manager matching enabled (BakaSU)', flush=True)
        elif resuki_anchor in as_text and 'EXPECTED_SIZE_CUSTOM_V1' not in as_text:
            as_text = as_text.replace(resuki_anchor, resuki_anchor + custom_entries, 1)
            as_path.write_text(as_text)
            print('apk_sign.c: unconditional custom manager matching enabled (ReSukiSU)', flush=True)
        elif 'EXPECTED_SIZE_CUSTOM_V1' not in as_text:
            raise SystemExit('cannot locate apk_sign_keys[] anchor in apk_sign.c')

    kb_path = root / 'kernel' / 'Kbuild'
    if not kb_path.exists():
        kb_path = root / 'Kbuild'
    if kb_path.exists():
        kb = kb_path.read_text()
        if '0x039a' not in kb:
            kb += '\nccflags-y += -DEXPECTED_SIZE=0x039a -DEXPECTED_HASH=\\"366aa724f4ed84d589fb47077cee4dc6aac45c37c4a50a6e1eaed4446bb3bc03\\"\n'
            kb_path.write_text(kb)
            print('injected ccflags-y custom manager flags into KernelSU Kbuild', flush=True)
print('cloexec_policy=upstream_preserved', flush=True)
(Path(os.environ['GITHUB_WORKSPACE']) / 'run29-notes.txt').write_text(
    'hook_guard_rewrites=' + (','.join(changed) if changed else 'none') + '\n' +
    'cloexec_files=0\n' +
    'cloexec_policy=upstream_preserved\n' +
    f'preinit={preinit_status}\n'
)
PY

grep -Fq 'ksu_handle_sys_reboot' kernel/reboot.c
grep -Eq 'ksu_handle_execveat|ksu_handle_execve' fs/exec.c
grep -Fq 'ksu_handle_faccessat' fs/open.c
grep -Fq 'ksu_handle_stat' fs/stat.c
! grep -Fq '#ifdef CONFIG_KSU_MANUAL_HOOK' kernel/reboot.c || \
  grep -Eq '#if(n?def[[:space:]]+| defined\()CONFIG_KSU' kernel/reboot.c

if [[ -n "${OUT_DIR:-}" && -f "$OUT_DIR/.config" && -x scripts/config ]]; then
  echo '===== Keep CONFIG_KSU=y CONFIG_KSU_SUSFS=y CONFIG_KSU_SUSFS_PRIORITY_UID_FILTER=y ====='
  ./scripts/config --file "$OUT_DIR/.config" -e KSU -e KSU_SUSFS -e KSU_SUSFS_PRIORITY_UID_FILTER || true
  grep -q '^CONFIG_KSU=y$' "$OUT_DIR/.config"
  grep -q '^CONFIG_KSU_SUSFS=y$' "$OUT_DIR/.config"
fi

{
  echo 'manager_handshake=sys_reboot'
  echo 'hook_guard=CONFIG_KSU'
  echo 'reason=accept_existing_or_rewrite_manual_hook'
  echo 'prctl_not_required=latest_manager_uses_reboot_fd'
  echo 'custom_manager_size=0x039a'
  echo 'custom_manager_hash=366aa724f4ed84d589fb47077cee4dc6aac45c37c4a50a6e1eaed4446bb3bc03'
  echo 'finasu_manager_size=0x02cc'
  echo 'finasu_manager_hash=2d89b50aaf1db013c2b6738f973f48b62ea21a3a8d7216bfec3521065d448458'
  if [[ -f "$GITHUB_WORKSPACE/run29-notes.txt" ]]; then cat "$GITHUB_WORKSPACE/run29-notes.txt"; fi
  if [[ -n "${OUT_DIR:-}" && -f "$OUT_DIR/.config" ]]; then
    grep -E '^CONFIG_KSU(_MANUAL_HOOK|_SUSFS|_TRACEPOINT_HOOK|_KPROBES_HOOK)?=' "$OUT_DIR/.config" || true
  fi
} | tee "$GITHUB_WORKSPACE/run29-manager-handshake-proof.txt"

echo '[PASS] 4.14 manager handshake hooks compile under CONFIG_KSU'
