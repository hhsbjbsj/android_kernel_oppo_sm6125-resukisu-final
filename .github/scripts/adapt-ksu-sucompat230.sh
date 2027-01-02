#!/usr/bin/env bash
set -Eeuo pipefail
echo '===== Keep ReSukiSU/SukiSU sucompat on 4.14 user-pointer ABI + allow_shell ====='

python3 -u - <<'PY'
from pathlib import Path
import re

files = []
for rel in (
    'KernelSU/kernel/feature/sucompat.c',
    'drivers/kernelsu/feature/sucompat.c',
    'KernelSU/kernel/sucompat.c',
    'drivers/kernelsu/sucompat.c',
):
    p = Path(rel)
    if p.is_file():
        files.append(p.resolve())

seen = set()
uniq = []
for p in files:
    key = (p.stat().st_ino, p.stat().st_dev)
    if key in seen:
        continue
    seen.add(key)
    uniq.append(p)
if not uniq:
    found = list(Path('.').rglob('sucompat.c'))
    raise SystemExit('sucompat.c not found: %s' % found[:8])

FA_USER = '''int ksu_handle_faccessat(int *dfd, const char __user **filename_user, int *mode, int *__unused_flags)
{
	char path[sizeof(su_path) + 1] = { 0 };

	if (unlikely(!filename_user || !*filename_user))
		return 0;
	if (ksu_strncpy_from_user_nofault(path, *filename_user, sizeof(path)) < 0)
		return 0;
	if (likely(memcmp(path, su_path, sizeof(su_path))))
		return 0;
	if (current_chrooted()) {
		pr_err("ksu_handle_faccessat: su found but NOT allowed! Because current process is running in chrooted environment\n");
		return 0;
	}
	pr_info("ksu_handle_faccessat: su->sh!\n");
	*filename_user = sh_user_path();
	return 0;
}'''

FA_USER_SU = FA_USER.replace('su_path', 'su')


def pick_names(text):
    if re.search(r'\bsu_path\b', text):
        return 'su_path', FA_USER
    return 'su', FA_USER_SU


def adapt_c(path: Path):
    t = path.read_text()
    changed = []
    su_name, fa_body = pick_names(t)

    # In ReSukiSU, disable the GKI struct filename ** handler so that the 4.14
    # const char __user **filename_user handler with sh_user_path() in the #else branch is compiled.
    if re.search(r'#ifdef CONFIG_KSU_SUSFS\s*\nint ksu_handle_faccessat\(int \*dfd, struct filename \*\*filename,', t):
        t = re.sub(
            r'#ifdef CONFIG_KSU_SUSFS\s*\nint ksu_handle_faccessat\(int \*dfd, struct filename \*\*filename,',
            '#if 0 /* SM6125 4.14: uses user-pointer faccessat */\nint ksu_handle_faccessat(int *dfd, struct filename **filename,',
            t,
            count=1,
        )
        changed.append('disabled GKI faccessat in favor of 4.14 user-pointer handler')

    if re.search(r'#ifdef CONFIG_KSU_SUSFS\s*\nint ksu_handle_stat\(int \*dfd, struct filename \*\*filename,', t):
        t = re.sub(
            r'#ifdef CONFIG_KSU_SUSFS\s*\nint ksu_handle_stat\(int \*dfd, struct filename \*\*filename,',
            '#if 0 /* SM6125 4.14: uses user-pointer stat */\nint ksu_handle_stat(int *dfd, struct filename **filename,',
            t,
            count=1,
        )
        changed.append('disabled GKI stat in favor of 4.14 user-pointer handler')

    # Fallback for trees where user-pointer handler is not already in #else branch
    if 'const char __user **filename_user' not in t:
        fa_fn = re.compile(
            r'int ksu_handle_faccessat\s*\(\s*int \*dfd,\s*(?:struct filename \*\*filename|const char __user \*\*filename_user),\s*int \*mode,\s*int \*\w+\s*\)\s*\{.*?\n\}',
            re.S,
        )
        m = fa_fn.search(t)
        if m:
            t = t[:m.start()] + fa_body + t[m.end():]
            changed.append('faccessat: installed 4.14 user-pointer handler')

        t2, n = re.subn(
            r'int ksu_handle_stat\s*\(\s*int \*dfd,\s*struct filename \*\*filename,\s*int \*flags\s*\)',
            'int ksu_handle_stat(int *dfd, const char __user **filename_user, int *flags)',
            t,
        )
        if n:
            t = t2
            changed.append('stat proto rewritten to user-pointer x%d' % n)
            t = t.replace('(*filename)->name', 'ksu_stat_user_path')
            if 'ksu_stat_user_path' in t and 'filename_user' in t:
                stat_user = '''int ksu_handle_stat(int *dfd, const char __user **filename_user, int *flags)
{
	char path[sizeof(%s) + 1] = { 0 };

	if (unlikely(!filename_user || !*filename_user))
		return 0;
	if (ksu_strncpy_from_user_nofault(path, *filename_user, sizeof(path)) < 0)
		return 0;
	if (likely(memcmp(path, %s, sizeof(%s))))
		return 0;
	*filename_user = sh_user_path();
	return 0;
}''' % (su_name, su_name, su_name)
                t = re.sub(
                    r'int ksu_handle_stat\s*\(\s*int \*dfd,\s*const char __user \*\*filename_user,\s*int \*flags\s*\)\s*\{.*?\n\}',
                    stat_user,
                    t,
                    count=1,
                    flags=re.S,
                )
                changed.append('stat: installed 4.14 user-pointer handler')

    t = re.sub(
        r'#if LINUX_VERSION_CODE >= KERNEL_VERSION\(\s*6\s*,\s*1\s*,\s*0\s*\)(?:\s*&&\s*defined\(\s*CONFIG_KSU_SUSFS\s*\))?\s*',
        '#if 0 /* SM6125 4.14: never take GKI filename** sucompat */\n',
        t,
    )

    if not re.search(r'int ksu_handle_faccessat\s*\(\s*int \*dfd,\s*const char __user \*\*filename_user', t):
        raise SystemExit('%s: faccessat still not user-pointer' % path)

    path.write_text(t)
    print('%s: %s' % (path, '; '.join(changed) or 'unchanged'), flush=True)


def adapt_h(path: Path):
    if not path.exists():
        return
    h = path.read_text()
    if '#ifdef CONFIG_KSU_SUSFS\nint ksu_handle_faccessat(int *dfd, struct filename **filename' in h:
        h = h.replace(
            '#ifdef CONFIG_KSU_SUSFS\nint ksu_handle_faccessat(int *dfd, struct filename **filename',
            '#if 0 /* 4.14 user-pointer sucompat */\nint ksu_handle_faccessat(int *dfd, struct filename **filename',
        )
    else:
        h = re.sub(
            r'int ksu_handle_faccessat\s*\(\s*int \*dfd,\s*struct filename \*\*filename,\s*int \*mode,\s*int \*\w+\s*\)\s*;',
            'int ksu_handle_faccessat(int *dfd, const char __user **filename_user, int *mode, int *__unused_flags);',
            h,
        )
        h = re.sub(
            r'int ksu_handle_stat\s*\(\s*int \*dfd,\s*struct filename \*\*filename,\s*int \*flags\s*\)\s*;',
            'int ksu_handle_stat(int *dfd, const char __user **filename_user, int *flags);',
            h,
        )
    path.write_text(h)
    print('updated', path, flush=True)


def enable_allow_shell():
    init_paths = [
        Path('KernelSU/kernel/core/init.c'),
        Path('drivers/kernelsu/core/init.c'),
        Path('KernelSU/kernel/init.c'),
        Path('drivers/kernelsu/init.c'),
    ]
    for p in init_paths:
        if not p.is_file():
            continue
        it = p.read_text()
        it2 = re.sub(
            r'#ifdef CONFIG_KSU_DEBUG\s*\nbool allow_shell = true;\s*\n#else\s*\nbool allow_shell = false;\s*\n#endif',
            'bool allow_shell = true; /* enabled for adb shell su */',
            it
        )
        if it2 != it:
            p.write_text(it2)
            print(f'{p}: set allow_shell = true for adb shell su', flush=True)
        elif 'bool allow_shell = false;' in it:
            it2 = it.replace('bool allow_shell = false;', 'bool allow_shell = true;')
            p.write_text(it2)
            print(f'{p}: replaced allow_shell false -> true', flush=True)




def fix_post_execve_flag(path: Path):
    t = path.read_text()
    old = """int ksu_handle_post_execve_common(int *fd, const char **filename, void *argv, void *envp, int *flags, int *retval)
{
    if (likely(!test_thread_flag(TIF_PROC_IN_KSU_EXECVE))) {
        return -EINVAL;
    }"""
    new = old + "\n    clear_thread_flag(TIF_PROC_IN_KSU_EXECVE);"
    if "clear_thread_flag(TIF_PROC_IN_KSU_EXECVE);" not in t:
        if old in t:
            path.write_text(t.replace(old, new, 1))
            print(f"{path}: cleared TIF_PROC_IN_KSU_EXECVE in ksu_handle_post_execve_common", flush=True)


def allow_userdebug_adbd_su():
    # On userdebug/ro.secure=0 ROMs (e.g. ColorOS 17 port), adbd runs as uid=0 in u:r:su:s0
    # rather than u:r:ksu:s0 or uid=2000. Upstream ksu_is_uid_granted_root(0) only accepts
    # is_ksu_domain(), causing `adb shell su` to fail with "inaccessible or not found" even
    # when Shell is granted in the manager. Allow u:r:su:s0 (uid=0) when allow_shell is true.
    sel_h = Path('KernelSU/kernel/selinux/selinux.h')
    sel_c = Path('KernelSU/kernel/selinux/selinux.c')
    al_c = Path('KernelSU/kernel/policy/allowlist.c')
    adb_only_c = Path('KernelSU/kernel/feature/shell_su_adb_only.c')

    if sel_h.is_file():
        s = sel_h.read_text()
        if 'LEGACY_SU_CONTEXT' not in s:
            assert '#define ADBD_CONTEXT "u:r:adbd:s0"' in s, 'ADBD_CONTEXT not found in selinux.h'
            s = s.replace(
                '#define ADBD_CONTEXT "u:r:adbd:s0"',
                '#define ADBD_CONTEXT "u:r:adbd:s0"\n#define LEGACY_SU_CONTEXT "u:r:su:s0"',
                1,
            )
            assert 'bool is_adbd(const struct cred *cred);' in s, 'is_adbd decl not found in selinux.h'
            s = s.replace(
                'bool is_adbd(const struct cred *cred);',
                'bool is_adbd(const struct cred *cred);\nbool is_legacy_su_domain(const struct cred *cred);',
                1,
            )
            sel_h.write_text(s)
            print(f'{sel_h}: added LEGACY_SU_CONTEXT + is_legacy_su_domain', flush=True)

    if sel_c.is_file():
        s = sel_c.read_text()
        if 'cached_legacy_su_sid' not in s:
            assert 'static u32 cached_adbd_sid __read_mostly = 0;' in s, 'cached_adbd_sid not found in selinux.c'
            s = s.replace(
                'static u32 cached_adbd_sid __read_mostly = 0;',
                'static u32 cached_adbd_sid __read_mostly = 0;\nstatic u32 cached_legacy_su_sid __read_mostly = 0;',
                1,
            )
            cache_anchor = """    err = security_secctx_to_secid(ADBD_CONTEXT, strlen(ADBD_CONTEXT), &cached_adbd_sid);
    if (err) {
        pr_warn("Failed to cache adbd SID: %d\\n", err);
        cached_adbd_sid = 0;
    } else {
        pr_info("Cached adbd SID: %u\\n", cached_adbd_sid);
    }"""
            assert cache_anchor in s, 'cache_sid adbd block not found in selinux.c'
            cache_add = """

    err = security_secctx_to_secid(LEGACY_SU_CONTEXT, strlen(LEGACY_SU_CONTEXT), &cached_legacy_su_sid);
    if (err) {
        cached_legacy_su_sid = 0;
    } else {
        pr_info("Cached legacy su SID: %u\\n", cached_legacy_su_sid);
    }"""
            s = s.replace(cache_anchor, cache_anchor + cache_add, 1)
            fn_anchor = """bool is_adbd(const struct cred *cred)
{
    return is_sid_match(cred, cached_adbd_sid, ADBD_CONTEXT);
}"""
            assert fn_anchor in s, 'is_adbd def not found in selinux.c'
            fn_add = """

bool is_legacy_su_domain(const struct cred *cred)
{
    return is_sid_match(cred, cached_legacy_su_sid, LEGACY_SU_CONTEXT);
}"""
            s = s.replace(fn_anchor, fn_anchor + fn_add, 1)
            sel_c.write_text(s)
            print(f'{sel_c}: added cached_legacy_su_sid + is_legacy_su_domain', flush=True)

    if al_c.is_file():
        s = al_c.read_text()
        old_al = """bool ksu_is_uid_granted_root(uid_t uid)
{
    if (unlikely(uid == 0)) {
        // already root, but only allow our domain.
        return is_ksu_domain();
    }
    return __ksu_is_allow_uid(uid);
}"""
        new_al = """bool ksu_is_uid_granted_root(uid_t uid)
{
    if (unlikely(uid == 0)) {
        // already root: allow ksu domain and userdebug adbd root shell (u:r:su:s0) when allow_shell is enabled.
        return is_ksu_domain() || (allow_shell && is_legacy_su_domain(current_cred()));
    }
    return __ksu_is_allow_uid(uid);
}"""
        if 'is_legacy_su_domain(current_cred())' not in s:
            assert old_al in s, 'ksu_is_uid_granted_root not found in allowlist.c'
            al_c.write_text(s.replace(old_al, new_al, 1))
            print(f'{al_c}: allowed uid=0 u:r:su:s0 when allow_shell=true', flush=True)

    if adb_only_c.is_file():
        s = adb_only_c.read_text()
        old_ao = 'if (is_adbd(cred) || is_task_ksu_domain(cred)) {'
        new_ao = 'if (is_adbd(cred) || is_task_ksu_domain(cred) || is_legacy_su_domain(cred)) {'
        if 'is_legacy_su_domain(cred)' not in s and old_ao in s:
            adb_only_c.write_text(s.replace(old_ao, new_ao, 1))
            print(f'{adb_only_c}: recognize u:r:su:s0 adbd ancestor in shell_su_adb_only', flush=True)

for cpath in uniq:
    adapt_c(cpath)
    fix_post_execve_flag(cpath)
    adapt_h(cpath.with_suffix('.h'))

enable_allow_shell()
allow_userdebug_adbd_su()

print('[PASS] sucompat kept on 4.14 user-pointer ABI with valid userspace stack paths and allow_shell=true', flush=True)
PY

echo '[PASS] ReSukiSU/SukiSU sucompat aligned to 4.14 user_path_at hooks and adb shell enabled'
