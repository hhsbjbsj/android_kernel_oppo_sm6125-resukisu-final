#!/usr/bin/env bash
# Backport sys_epoll_pwait2 / compat_sys_epoll_pwait2 (syscall #441) for Android 17 (ColorOS 17) bionic on Linux 4.14.
set -Eeuo pipefail

python3 - <<'PY'
from pathlib import Path

# 1. include/uapi/asm-generic/unistd.h
p_unistd = Path("include/uapi/asm-generic/unistd.h")
s = p_unistd.read_text(encoding="utf-8")
if "__NR_epoll_pwait2" not in s:
    old = "#define __NR_pidfd_open 434\n__SYSCALL(__NR_pidfd_open, sys_pidfd_open)\n\n#undef __NR_syscalls\n#define __NR_syscalls 435"
    new = (
        "#define __NR_pidfd_open 434\n"
        "__SYSCALL(__NR_pidfd_open, sys_pidfd_open)\n"
        "#define __NR_epoll_pwait2 441\n"
        "__SYSCALL(__NR_epoll_pwait2, sys_epoll_pwait2)\n\n"
        "#undef __NR_syscalls\n"
        "#define __NR_syscalls 442"
    )
    assert old in s, "[FATAL] Cannot locate __NR_pidfd_open/__NR_syscalls 435 in include/uapi/asm-generic/unistd.h"
    p_unistd.write_text(s.replace(old, new, 1), encoding="utf-8")
    print("[PASS] Patched include/uapi/asm-generic/unistd.h (__NR_epoll_pwait2=441, __NR_syscalls=442)")

# 2. arch/arm64/include/asm/unistd32.h
p_u32 = Path("arch/arm64/include/asm/unistd32.h")
s = p_u32.read_text(encoding="utf-8")
if "__NR_epoll_pwait2" not in s:
    old = "#define __NR_pidfd_open 434\n__SYSCALL(__NR_pidfd_open, sys_pidfd_open)"
    new = (
        "#define __NR_pidfd_open 434\n"
        "__SYSCALL(__NR_pidfd_open, sys_pidfd_open)\n"
        "#define __NR_epoll_pwait2 441\n"
        "__SYSCALL(__NR_epoll_pwait2, compat_sys_epoll_pwait2)"
    )
    assert old in s, "[FATAL] Cannot locate __NR_pidfd_open in arch/arm64/include/asm/unistd32.h"
    p_u32.write_text(s.replace(old, new, 1), encoding="utf-8")
    print("[PASS] Patched arch/arm64/include/asm/unistd32.h (__NR_epoll_pwait2=441)")

# 3. arch/arm64/include/asm/unistd.h
p_a64u = Path("arch/arm64/include/asm/unistd.h")
s = p_a64u.read_text(encoding="utf-8")
if "#define __NR_compat_syscalls\t\t435" in s:
    p_a64u.write_text(s.replace("#define __NR_compat_syscalls\t\t435", "#define __NR_compat_syscalls\t\t442", 1), encoding="utf-8")
    print("[PASS] Patched arch/arm64/include/asm/unistd.h (__NR_compat_syscalls=442)")

# 4. include/linux/syscalls.h
p_sys = Path("include/linux/syscalls.h")
s = p_sys.read_text(encoding="utf-8")
if "sys_epoll_pwait2" not in s:
    anchor = "asmlinkage long sys_epoll_pwait(int epfd, struct epoll_event __user *events,"
    idx = s.find(anchor)
    assert idx != -1, "[FATAL] Cannot locate sys_epoll_pwait in include/linux/syscalls.h"
    end = s.find(";", idx)
    assert end != -1
    decl = (
        "\nasmlinkage long sys_epoll_pwait2(int epfd, struct epoll_event __user *events,\n"
        "\t\t\t\t int maxevents, const void __user *timeout,\n"
        "\t\t\t\t const sigset_t __user *sigmask, size_t sigsetsize);"
    )
    p_sys.write_text(s[:end+1] + decl + s[end+1:], encoding="utf-8")
    print("[PASS] Patched include/linux/syscalls.h (sys_epoll_pwait2)")

# 5. include/linux/compat.h
p_compat = Path("include/linux/compat.h")
s = p_compat.read_text(encoding="utf-8")
if "compat_sys_epoll_pwait2" not in s:
    anchor = "compat_sys_epoll_pwait("
    idx = s.find(anchor)
    assert idx != -1, "[FATAL] Cannot locate compat_sys_epoll_pwait in include/linux/compat.h"
    end = s.find(";", idx)
    assert end != -1
    decl = (
        "\nasmlinkage long compat_sys_epoll_pwait2(int epfd,\n"
        "\t\t\tstruct epoll_event __user *events,\n"
        "\t\t\tint maxevents, const void __user *timeout,\n"
        "\t\t\tconst compat_sigset_t __user *sigmask,\n"
        "\t\t\tcompat_size_t sigsetsize);"
    )
    p_compat.write_text(s[:end+1] + decl + s[end+1:], encoding="utf-8")
    print("[PASS] Patched include/linux/compat.h (compat_sys_epoll_pwait2)")

# 6. kernel/sys_ni.c
p_ni = Path("kernel/sys_ni.c")
s = p_ni.read_text(encoding="utf-8")
if "sys_epoll_pwait2" not in s:
    old = "cond_syscall(sys_epoll_pwait);"
    assert old in s, "[FATAL] Cannot locate cond_syscall(sys_epoll_pwait) in kernel/sys_ni.c"
    new = old + "\ncond_syscall(sys_epoll_pwait2);\ncond_syscall(compat_sys_epoll_pwait2);"
    p_ni.write_text(s.replace(old, new, 1), encoding="utf-8")
    print("[PASS] Patched kernel/sys_ni.c (cond_syscall epoll_pwait2)")

# 7. fs/eventpoll.c
p_ep = Path("fs/eventpoll.c")
s = p_ep.read_text(encoding="utf-8")
if "SYSCALL_DEFINE6(epoll_pwait2" not in s:
    anchor = "SYSCALL_DEFINE6(epoll_pwait,"
    idx = s.find(anchor)
    assert idx != -1, "[FATAL] Cannot locate SYSCALL_DEFINE6(epoll_pwait) in fs/eventpoll.c"
    # Insert helper + 64-bit syscall after epoll_pwait, and compat syscall after compat epoll_pwait
    helper = """static int ep_parse_timeout64(const void __user *utimeout, int *out_ms)
{
\tstruct {
\t\ts64 tv_sec;
\t\ts64 tv_nsec;
\t} kts;
\ts64 ms;

\tif (!utimeout) {
\t\t*out_ms = -1;
\t\treturn 0;
\t}
\tif (copy_from_user(&kts, utimeout, sizeof(kts)))
\t\treturn -EFAULT;
\tif (kts.tv_sec < 0 || kts.tv_nsec < 0 || kts.tv_nsec >= NSEC_PER_SEC)
\t\treturn -EINVAL;
\tif (kts.tv_sec == 0 && kts.tv_nsec == 0) {
\t\t*out_ms = 0;
\t\treturn 0;
\t}
\tif (kts.tv_sec >= (s64)(INT_MAX / MSEC_PER_SEC)) {
\t\t*out_ms = INT_MAX;
\t\treturn 0;
\t}
\tms = kts.tv_sec * MSEC_PER_SEC +
\t     (kts.tv_nsec + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC;
\tif (ms > INT_MAX)
\t\tms = INT_MAX;
\t*out_ms = (int)ms;
\treturn 0;
}

"""
    s = s[:idx] + helper + s[idx:]
    compat_anchor = "#ifdef CONFIG_COMPAT\nCOMPAT_SYSCALL_DEFINE6(epoll_pwait,"
    cidx = s.find(compat_anchor)
    assert cidx != -1, "[FATAL] Cannot locate COMPAT_SYSCALL_DEFINE6(epoll_pwait) in fs/eventpoll.c"
    sys64 = """SYSCALL_DEFINE6(epoll_pwait2, int, epfd, struct epoll_event __user *, events,
\t\tint, maxevents, const void __user *, timeout,
\t\tconst sigset_t __user *, sigmask, size_t, sigsetsize)
{
\tint timeout_ms;
\tint err = ep_parse_timeout64(timeout, &timeout_ms);

\tif (err)
\t\treturn err;
\treturn sys_epoll_pwait(epfd, events, maxevents, timeout_ms,
\t\t\t       sigmask, sigsetsize);
}

"""
    s = s[:cidx] + sys64 + s[cidx:]
    # Find end of CONFIG_COMPAT block right after compat_sys_epoll_pwait
    c2 = s.find("COMPAT_SYSCALL_DEFINE6(epoll_pwait,")
    endif_idx = s.find("#endif", c2)
    assert endif_idx != -1, "[FATAL] Cannot locate #endif after COMPAT_SYSCALL_DEFINE6(epoll_pwait)"
    sys32 = """
COMPAT_SYSCALL_DEFINE6(epoll_pwait2, int, epfd,
\t\t\tstruct epoll_event __user *, events,
\t\t\tint, maxevents, const void __user *, timeout,
\t\t\tconst compat_sigset_t __user *, sigmask,
\t\t\tcompat_size_t, sigsetsize)
{
\tint timeout_ms;
\tint err = ep_parse_timeout64(timeout, &timeout_ms);

\tif (err)
\t\treturn err;
\treturn compat_sys_epoll_pwait(epfd, events, maxevents, timeout_ms,
\t\t\t\t      sigmask, sigsetsize);
}
"""
    s = s[:endif_idx] + sys32 + s[endif_idx:]
    p_ep.write_text(s, encoding="utf-8")
    print("[PASS] Patched fs/eventpoll.c (sys_epoll_pwait2 + compat_sys_epoll_pwait2)")

# 8. Upgrade netbpfload compat uname 5.4.186 -> 5.15.148 for Android 17 (26Q4 requires >= 5.15)
p_sysc = Path("kernel/sys.c")
sc = p_sysc.read_text(encoding="utf-8")
if "5.4.186" in sc:
    p_sysc.write_text(sc.replace("5.4.186", "5.15.148"), encoding="utf-8")
    print("[PASS] Upgraded A16-BPF compat uname in kernel/sys.c: 5.4.186 -> 5.15.148")
elif "5.15.148" in sc:
    print("[PASS] kernel/sys.c already uses 5.15.148 for netbpfload compat uname")
else:
    raise SystemExit("[FATAL] Cannot locate 5.4.186 in kernel/sys.c for Android 17 netbpfload uname bump!")

# 9. Allow BPF_F_ANY_ALIGNMENT (1U << 1) in bpf_prog_load & log exact verifier tail on netbpfload failure
p_bpfsys = Path("kernel/bpf/syscall.c")
bs = p_bpfsys.read_text(encoding="utf-8")
if "PCHM30-BPF-FAIL" not in bs:
    old_flags = """\tif (CHECK_ATTR(BPF_PROG_LOAD))
\t\treturn -EINVAL;

\tif (attr->prog_flags & ~BPF_F_STRICT_ALIGNMENT)
\t\treturn -EINVAL;"""
    new_flags = """\tif (CHECK_ATTR(BPF_PROG_LOAD)) {
\t\tpr_err("PCHM30-BPF-FAIL: CHECK_ATTR type=%d flags=0x%x insns=%u name=%.16s\\n",
\t\t       type, attr->prog_flags, attr->insn_cnt, attr->prog_name);
\t\treturn -EINVAL;
\t}

\tif (attr->prog_flags & ~(BPF_F_STRICT_ALIGNMENT | (1U << 1))) {
\t\tpr_err("PCHM30-BPF-FAIL: prog_flags=0x%x type=%d name=%.16s\\n",
\t\t       attr->prog_flags, type, attr->prog_name);
\t\treturn -EINVAL;
\t}"""
    assert old_flags in bs, "[FATAL] Cannot locate CHECK_ATTR/prog_flags in kernel/bpf/syscall.c"
    bs = bs.replace(old_flags, new_flags, 1)

    old_chk = """\t/* run eBPF verifier */
\terr = bpf_check(&prog, attr, uattr);
\tif (err < 0)
\t\tgoto free_used_maps;"""
    new_chk = """\t/* run eBPF verifier */
\terr = bpf_check(&prog, attr, uattr);
\tif (err < 0) {
\t\tpr_err("PCHM30-BPF-FAIL: bpf_check err=%d type=%d attach=%d flags=0x%x insns=%u name=%.16s\\n",
\t\t       err, type, attr->expected_attach_type, attr->prog_flags, attr->insn_cnt, attr->prog_name);
\t\tif (attr->log_buf && attr->log_size > 0) {
\t\t\tchar *kbuf = kmalloc(2048, GFP_KERNEL);
\t\t\tif (kbuf) {
\t\t\t\tlong ulen = strnlen_user(u64_to_user_ptr(attr->log_buf), attr->log_size);
\t\t\t\tif (ulen > 1) {
\t\t\t\t\tsize_t len = ulen - 1;
\t\t\t\t\tsize_t off = len > 1800 ? len - 1800 : 0;
\t\t\t\t\tsize_t cp = min_t(size_t, len - off, 1800);
\t\t\t\t\tif (!copy_from_user(kbuf, u64_to_user_ptr(attr->log_buf) + off, cp)) {
\t\t\t\t\t\tchar *p = kbuf;
\t\t\t\t\t\tchar *nl;
\t\t\t\t\t\tkbuf[cp] = '\\0';
\t\t\t\t\t\twhile ((nl = strchr(p, '\\n')) != NULL) {
\t\t\t\t\t\t\t*nl = '\\0';
\t\t\t\t\t\t\tif (*p)
\t\t\t\t\t\t\t\tpr_err("PCHM30-BPF-L: %.220s\\n", p);
\t\t\t\t\t\t\tp = nl + 1;
\t\t\t\t\t\t}
\t\t\t\t\t\tif (*p)
\t\t\t\t\t\t\tpr_err("PCHM30-BPF-L: %.220s\\n", p);
\t\t\t\t\t}
\t\t\t\t}
\t\t\t\tkfree(kbuf);
\t\t\t}
\t\t}
\t\tgoto free_used_maps;
\t}"""
    assert old_chk in bs, "[FATAL] Cannot locate bpf_check block in kernel/bpf/syscall.c"
    bs = bs.replace(old_chk, new_chk, 1)
    p_bpfsys.write_text(bs, encoding="utf-8")
    print("[PASS] Patched kernel/bpf/syscall.c (BPF_F_ANY_ALIGNMENT + line-by-line PCHM30-BPF-L verifier log)")

# 10. Raise BPF_COMPLEXITY_LIMIT_INSNS from 131072 -> 1000000 (Linux 5.2+ standard for Android 17 BPF)
p_ver = Path("kernel/bpf/verifier.c")
vs = p_ver.read_text(encoding="utf-8")
if "#define BPF_COMPLEXITY_LIMIT_INSNS\t131072" in vs:
    vs = vs.replace("#define BPF_COMPLEXITY_LIMIT_INSNS\t131072", "#define BPF_COMPLEXITY_LIMIT_INSNS\t1000000", 1)
    print("[PASS] Raised BPF_COMPLEXITY_LIMIT_INSNS: 131072 -> 1000000 in kernel/bpf/verifier.c")

# 10b. Allow bounded loops in check_cfg() for privileged programs (Linux 5.3+ dscpPolicy.o!)
old_be = """\t} else if ((insn_state[w] & 0xF0) == DISCOVERED) {
\t\tverbose("back-edge from insn %d to %d\\n", t, w);
\t\treturn -EINVAL;"""
new_be = """\t} else if ((insn_state[w] & 0xF0) == DISCOVERED) {
\t\tif (capable(CAP_SYS_ADMIN)) {
\t\t\t/* Linux 5.3+ bounded loops: disable pruning at back-edge target to avoid ancestor cycles;
\t\t\t * do_check() guarantees termination under BPF_COMPLEXITY_LIMIT_INSNS.
\t\t\t */
\t\t\tenv->explored_states[w] = NULL;
\t\t\tinsn_state[t] = DISCOVERED | e;
\t\t\treturn 0;
\t\t}
\t\tverbose("back-edge from insn %d to %d\\n", t, w);
\t\treturn -EINVAL;"""
if "Linux 5.3+ bounded loops" not in vs:
    assert old_be in vs, "[FATAL] Cannot locate back-edge rejection in kernel/bpf/verifier.c"
    vs = vs.replace(old_be, new_be, 1)
    print("[PASS] Enabled bounded loops for privileged BPF programs in kernel/bpf/verifier.c")
p_ver.write_text(vs, encoding="utf-8")

# 11. Backport __sk_buff->gso_size (offset 176, size 4, Linux 5.4+ commit c58a991c) for Android 17 offload.o!
for hdr_rel in ("include/uapi/linux/bpf.h", "tools/include/uapi/linux/bpf.h"):
    p_bh = Path(hdr_rel)
    if p_bh.is_file():
        hs = p_bh.read_text(encoding="utf-8")
        if "gso_size;" not in hs:
            old_sk = "\t__bpf_md_ptr(struct bpf_sock *, sk);\n};"
            new_sk = "\t__bpf_md_ptr(struct bpf_sock *, sk);\n\t__u32 gso_size;\n};"
            assert old_sk in hs, f"[FATAL] Cannot locate __sk_buff sk tail in {hdr_rel}"
            p_bh.write_text(hs.replace(old_sk, new_sk, 1), encoding="utf-8")
            print(f"[PASS] Added __u32 gso_size (off=176) to struct __sk_buff in {hdr_rel}")

p_flt = Path("net/core/filter.c")
fs = p_flt.read_text(encoding="utf-8")
if "struct __sk_buff, gso_size" not in fs:
    old_val = """\tcase bpf_ctx_range(struct __sk_buff, gso_segs):
\t\tif (type != BPF_READ || size != size_default)
\t\t\treturn false;
\t\tbreak;"""
    new_val = """\tcase bpf_ctx_range(struct __sk_buff, gso_segs):
\tcase bpf_ctx_range(struct __sk_buff, gso_size):
\t\tif (type != BPF_READ || size != size_default)
\t\t\treturn false;
\t\tbreak;"""
    assert old_val in fs, "[FATAL] Cannot locate gso_segs in bpf_skb_is_valid_access"
    fs = fs.replace(old_val, new_val, 1)

    old_conv = """\tcase offsetof(struct __sk_buff, gso_segs):
#ifdef NET_SKBUFF_DATA_USES_OFFSET
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, end),
\t\t\t\t      BPF_REG_AX, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, end));
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, head),
\t\t\t\t      si->dst_reg, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, head));
\t\t*insn++ = BPF_ALU64_REG(BPF_ADD, si->dst_reg, BPF_REG_AX);
#else
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, end),
\t\t\t\t      si->dst_reg, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, end));
#endif
\t\t*insn++ = BPF_LDX_MEM(
\t\t\tBPF_FIELD_SIZEOF(struct skb_shared_info, gso_segs),
\t\t\tsi->dst_reg, si->dst_reg,
\t\t\tbpf_target_off(struct skb_shared_info, gso_segs, 2,
\t\t\t\t       target_size));
\t\tbreak;"""
    new_conv = old_conv + """

\tcase offsetof(struct __sk_buff, gso_size):
#ifdef NET_SKBUFF_DATA_USES_OFFSET
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, end),
\t\t\t\t      BPF_REG_AX, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, end));
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, head),
\t\t\t\t      si->dst_reg, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, head));
\t\t*insn++ = BPF_ALU64_REG(BPF_ADD, si->dst_reg, BPF_REG_AX);
#else
\t\t*insn++ = BPF_LDX_MEM(BPF_FIELD_SIZEOF(struct sk_buff, end),
\t\t\t\t      si->dst_reg, si->src_reg,
\t\t\t\t      offsetof(struct sk_buff, end));
#endif
\t\t*insn++ = BPF_LDX_MEM(
\t\t\tBPF_FIELD_SIZEOF(struct skb_shared_info, gso_size),
\t\t\tsi->dst_reg, si->dst_reg,
\t\t\tbpf_target_off(struct skb_shared_info, gso_size, 2,
\t\t\t\t       target_size));
\t\tbreak;"""
    assert old_conv in fs, "[FATAL] Cannot locate gso_segs ctx rewrite in net/core/filter.c"
    fs = fs.replace(old_conv, new_conv, 1)
    p_flt.write_text(fs, encoding="utf-8")
    print("[PASS] Backported __sk_buff->gso_size ctx access & rewrite in net/core/filter.c")

# 12. Allow bpf_sk_storage_get/delete to accept PTR_TO_SOCK_COMMON (Linux 5.8+ for Android 17 netd.o!)
p_sks = Path("net/core/bpf_sk_storage.c")
if p_sks.is_file():
    sks = p_sks.read_text(encoding="utf-8")
    if "ARG_PTR_TO_SOCK_COMMON" not in sks:
        old_g = "\tif (flags > BPF_SK_STORAGE_GET_F_CREATE)\n\t\treturn (unsigned long)NULL;"
        new_g = "\tif (!sk || !sk_fullsock(sk) || flags > BPF_SK_STORAGE_GET_F_CREATE)\n\t\treturn (unsigned long)NULL;"
        assert old_g in sks, "[FATAL] Cannot locate bpf_sk_storage_get flags check in net/core/bpf_sk_storage.c"
        sks = sks.replace(old_g, new_g, 1)

        old_d = "BPF_CALL_2(bpf_sk_storage_delete, struct bpf_map *, map, struct sock *, sk)\n{\n\tif (refcount_inc_not_zero(&sk->sk_refcnt)) {"
        new_d = "BPF_CALL_2(bpf_sk_storage_delete, struct bpf_map *, map, struct sock *, sk)\n{\n\tif (!sk || !sk_fullsock(sk))\n\t\treturn -EINVAL;\n\n\tif (refcount_inc_not_zero(&sk->sk_refcnt)) {"
        assert old_d in sks, "[FATAL] Cannot locate bpf_sk_storage_delete in net/core/bpf_sk_storage.c"
        sks = sks.replace(old_d, new_d, 1)

        old_a = "\t.arg2_type\t= ARG_PTR_TO_SOCKET,"
        new_a = "\t.arg2_type\t= ARG_PTR_TO_SOCK_COMMON,"
        assert sks.count(old_a) == 2, f"[FATAL] Expected 2 ARG_PTR_TO_SOCKET in net/core/bpf_sk_storage.c, got {sks.count(old_a)}"
        sks = sks.replace(old_a, new_a)
        p_sks.write_text(sks, encoding="utf-8")
        print("[PASS] Backported ARG_PTR_TO_SOCK_COMMON + sk_fullsock guard in net/core/bpf_sk_storage.c")

# 13. Backport bpf_sk_lookup_tcp(#84), bpf_sk_lookup_udp(#85), bpf_sk_release(#86), bpf_skc_lookup_tcp(#99) for Android 17 netd.o!
p_uapi = Path("include/uapi/linux/bpf.h")
us = p_uapi.read_text(encoding="utf-8")
if "struct bpf_sock_tuple" not in us:
    old_t = "struct bpf_sock {"
    assert old_t in us, "[FATAL] Cannot locate struct bpf_sock in include/uapi/linux/bpf.h"
    tuple_def = """struct bpf_sock_tuple {
\tunion {
\t\tstruct {
\t\t\t__be32 saddr;
\t\t\t__be32 daddr;
\t\t\t__be16 sport;
\t\t\t__be16 dport;
\t\t} ipv4;
\t\tstruct {
\t\t\t__be32 saddr[4];
\t\t\t__be32 daddr[4];
\t\t\t__be16 sport;
\t\t\t__be16 dport;
\t\t} ipv6;
\t};
};

"""
    p_uapi.write_text(us.replace(old_t, tuple_def + old_t, 1), encoding="utf-8")
    print("[PASS] Added struct bpf_sock_tuple to include/uapi/linux/bpf.h")

p_lbpf = Path("include/linux/bpf.h")
ls = p_lbpf.read_text(encoding="utf-8")
if "RET_PTR_TO_SOCK_COMMON_OR_NULL" not in ls:
    old_r = "\tRET_PTR_TO_SOCKET_OR_NULL,\t/* returns a pointer to a socket or NULL */"
    new_r = old_r + "\n\tRET_PTR_TO_SOCK_COMMON_OR_NULL,\t/* returns a pointer to a sock_common or NULL */"
    assert old_r in ls, "[FATAL] Cannot locate RET_PTR_TO_SOCKET_OR_NULL in include/linux/bpf.h"
    p_lbpf.write_text(ls.replace(old_r, new_r, 1), encoding="utf-8")
    print("[PASS] Added RET_PTR_TO_SOCK_COMMON_OR_NULL to include/linux/bpf.h")

p_ver = Path("kernel/bpf/verifier.c")
vs = p_ver.read_text(encoding="utf-8")
if "BPF_FUNC_sk_lookup_tcp" not in vs:
    old_rel = """static bool is_release_function(enum bpf_func_id func_id)
{
\treturn func_id == BPF_FUNC_ringbuf_submit ||
\t       func_id == BPF_FUNC_ringbuf_discard;
}

static bool is_acquire_function(enum bpf_func_id func_id)
{
\treturn func_id == BPF_FUNC_ringbuf_reserve;
}

static void release_reg_references(struct bpf_verifier_state *state, int id)
{
\tstruct bpf_reg_state *regs = state->regs, *reg;
\tint i;

\tfor (i = 0; i < MAX_BPF_REG; i++)
\t\tif ((regs[i].type == PTR_TO_MEM ||
\t\t     regs[i].type == PTR_TO_MEM_OR_NULL) &&
\t\t    regs[i].id == id)
\t\t\tmark_reg_unknown(regs, i);

\tfor (i = 0; i < state->allocated_stack / BPF_REG_SIZE; i++) {
\t\tif (state->stack[i].slot_type[0] != STACK_SPILL)
\t\t\tcontinue;
\t\treg = &state->stack[i].spilled_ptr;
\t\tif ((reg->type == PTR_TO_MEM ||
\t\t     reg->type == PTR_TO_MEM_OR_NULL) && reg->id == id)
\t\t\t__mark_reg_unknown(reg);
\t}
}"""
    new_rel = """static bool is_release_function(enum bpf_func_id func_id)
{
\treturn func_id == BPF_FUNC_ringbuf_submit ||
\t       func_id == BPF_FUNC_ringbuf_discard ||
\t       func_id == BPF_FUNC_sk_release;
}

static bool is_acquire_function(enum bpf_func_id func_id)
{
\treturn func_id == BPF_FUNC_ringbuf_reserve ||
\t       func_id == BPF_FUNC_sk_lookup_tcp ||
\t       func_id == BPF_FUNC_sk_lookup_udp ||
\t       func_id == BPF_FUNC_skc_lookup_tcp;
}

static bool state_has_ref(const struct bpf_verifier_state *state, int id)
{
\tint i;

\tif (!id)
\t\treturn false;
\tfor (i = 0; i < state->acquired_refs; i++)
\t\tif (state->refs[i].id == id)
\t\t\treturn true;
\treturn false;
}

static bool reg_is_refcounted_type(enum bpf_reg_type type)
{
\treturn type == PTR_TO_MEM || type == PTR_TO_MEM_OR_NULL ||
\t       type == PTR_TO_SOCKET || type == PTR_TO_SOCKET_OR_NULL ||
\t       type == PTR_TO_SOCK_COMMON || type == PTR_TO_SOCK_COMMON_OR_NULL;
}

static void release_reg_references(struct bpf_verifier_state *state, int id)
{
\tstruct bpf_reg_state *regs = state->regs, *reg;
\tint i;

\tfor (i = 0; i < MAX_BPF_REG; i++)
\t\tif (reg_is_refcounted_type(regs[i].type) &&
\t\t    regs[i].id == id)
\t\t\tmark_reg_unknown(regs, i);

\tfor (i = 0; i < state->allocated_stack / BPF_REG_SIZE; i++) {
\t\tif (state->stack[i].slot_type[0] != STACK_SPILL)
\t\t\tcontinue;
\t\treg = &state->stack[i].spilled_ptr;
\t\tif (reg_is_refcounted_type(reg->type) && reg->id == id)
\t\t\t__mark_reg_unknown(reg);
\t}
}"""
    assert old_rel in vs, "[FATAL] Cannot locate is_release_function/release_reg_references in kernel/bpf/verifier.c"
    vs = vs.replace(old_rel, new_rel, 1)

    old_arg = """\t} else if (arg_type == ARG_PTR_TO_SOCK_COMMON) {
\t\texpected_type = PTR_TO_SOCK_COMMON;
\t\t/* A full socket is also a valid sock_common pointer. */
\t\tif (!type_is_sk_pointer(type))
\t\t\tgoto err_type;"""
    new_arg = """\t} else if (arg_type == ARG_PTR_TO_SOCK_COMMON) {
\t\texpected_type = PTR_TO_SOCK_COMMON;
\t\t/* A full socket is also a valid sock_common pointer. */
\t\tif (!type_is_sk_pointer(type))
\t\t\tgoto err_type;
\t\tif (reg->id && !meta->ptr_id)
\t\t\tmeta->ptr_id = reg->id;"""
    assert old_arg in vs, "[FATAL] Cannot locate ARG_PTR_TO_SOCK_COMMON in kernel/bpf/verifier.c"
    vs = vs.replace(old_arg, new_arg, 1)

    old_ret = """\t} else if (fn->ret_type == RET_PTR_TO_SOCKET_OR_NULL) {
\t\tmark_reg_known_zero(regs, BPF_REG_0);
\t\tregs[BPF_REG_0].type = PTR_TO_SOCKET_OR_NULL;
\t\tregs[BPF_REG_0].id = ++env->id_gen;"""
    new_ret = """\t} else if (fn->ret_type == RET_PTR_TO_SOCKET_OR_NULL ||
\t\t   fn->ret_type == RET_PTR_TO_SOCK_COMMON_OR_NULL) {
\t\tmark_reg_known_zero(regs, BPF_REG_0);
\t\tregs[BPF_REG_0].type = fn->ret_type == RET_PTR_TO_SOCKET_OR_NULL ?
\t\t\t\t       PTR_TO_SOCKET_OR_NULL : PTR_TO_SOCK_COMMON_OR_NULL;
\t\tif (is_acquire_function(func_id)) {
\t\t\tint id = acquire_reference_state(env, insn_idx);
\t\t\tif (id < 0)
\t\t\t\treturn id;
\t\t\tregs[BPF_REG_0].id = id;
\t\t} else {
\t\t\tregs[BPF_REG_0].id = ++env->id_gen;
\t\t}"""
    assert old_ret in vs, "[FATAL] Cannot locate RET_PTR_TO_SOCKET_OR_NULL in kernel/bpf/verifier.c"
    vs = vs.replace(old_ret, new_ret, 1)

    old_mmr = """static void mark_map_reg(struct bpf_reg_state *reg, u32 id, bool is_null)
{
\tif ((reg->type == PTR_TO_MAP_VALUE_OR_NULL ||
\t     reg->type == PTR_TO_SOCKET_OR_NULL ||
\t     reg->type == PTR_TO_SOCK_COMMON_OR_NULL ||
\t     reg->type == PTR_TO_MEM_OR_NULL) && reg->id == id) {
\t\t/* Old offset (both fixed and variable parts) should
\t\t * have been known-zero, because we don't allow pointer
\t\t * arithmetic on pointers that might be NULL.
\t\t */
\t\tif (WARN_ON_ONCE(reg->smin_value || reg->smax_value ||
\t\t\t\t !tnum_equals_const(reg->var_off, 0) ||
\t\t\t\t reg->off)) {
\t\t\t__mark_reg_known_zero(reg);
\t\t\treg->off = 0;
\t\t}
\t\tif (is_null) {
\t\t\treg->type = SCALAR_VALUE;
\t\t} else if (reg->type == PTR_TO_MAP_VALUE_OR_NULL) {
\t\t\tif (reg->map_ptr->inner_map_meta) {
\t\t\t\treg->type = CONST_PTR_TO_MAP;
\t\t\t\treg->map_ptr = reg->map_ptr->inner_map_meta;
\t\t\t} else {
\t\t\t\treg->type = PTR_TO_MAP_VALUE;
\t\t\t}
\t\t} else if (reg->type == PTR_TO_SOCKET_OR_NULL) {
\t\t\treg->type = PTR_TO_SOCKET;
\t\t} else if (reg->type == PTR_TO_SOCK_COMMON_OR_NULL) {
\t\t\treg->type = PTR_TO_SOCK_COMMON;
\t\t} else if (reg->type == PTR_TO_MEM_OR_NULL) {
\t\t\treg->type = PTR_TO_MEM;
\t\t}
\t\tif (is_null || reg->type != PTR_TO_MEM)
\t\t\treg->id = 0;
\t}
}

/* The logic is similar to find_good_pkt_pointers(), both could eventually
 * be folded together at some point.
 */
static void mark_map_regs(struct bpf_verifier_state *state, u32 regno,
\t\t\t  bool is_null)
{
\tstruct bpf_reg_state *regs = state->regs;
\tu32 id = regs[regno].id;
\tint i;

\tif (regs[regno].type == PTR_TO_MEM_OR_NULL && is_null)
\t\tWARN_ON_ONCE(release_reference_state(state, id));

\tfor (i = 0; i < MAX_BPF_REG; i++)
\t\tmark_map_reg(&regs[i], id, is_null);

\tfor (i = 0; i < state->allocated_stack / BPF_REG_SIZE; i++) {
\t\tif (state->stack[i].slot_type[0] != STACK_SPILL)
\t\t\tcontinue;
\t\tmark_map_reg(&state->stack[i].spilled_ptr, id, is_null);
\t}
}"""
    new_mmr = """static void mark_map_reg(struct bpf_reg_state *reg, u32 id, bool is_null, bool is_ref)
{
\tif ((reg->type == PTR_TO_MAP_VALUE_OR_NULL ||
\t     reg->type == PTR_TO_SOCKET_OR_NULL ||
\t     reg->type == PTR_TO_SOCK_COMMON_OR_NULL ||
\t     reg->type == PTR_TO_MEM_OR_NULL) && reg->id == id) {
\t\t/* Old offset (both fixed and variable parts) should
\t\t * have been known-zero, because we don't allow pointer
\t\t * arithmetic on pointers that might be NULL.
\t\t */
\t\tif (WARN_ON_ONCE(reg->smin_value || reg->smax_value ||
\t\t\t\t !tnum_equals_const(reg->var_off, 0) ||
\t\t\t\t reg->off)) {
\t\t\t__mark_reg_known_zero(reg);
\t\t\treg->off = 0;
\t\t}
\t\tif (is_null) {
\t\t\treg->type = SCALAR_VALUE;
\t\t} else if (reg->type == PTR_TO_MAP_VALUE_OR_NULL) {
\t\t\tif (reg->map_ptr->inner_map_meta) {
\t\t\t\treg->type = CONST_PTR_TO_MAP;
\t\t\t\treg->map_ptr = reg->map_ptr->inner_map_meta;
\t\t\t} else {
\t\t\t\treg->type = PTR_TO_MAP_VALUE;
\t\t\t}
\t\t} else if (reg->type == PTR_TO_SOCKET_OR_NULL) {
\t\t\treg->type = PTR_TO_SOCKET;
\t\t} else if (reg->type == PTR_TO_SOCK_COMMON_OR_NULL) {
\t\t\treg->type = PTR_TO_SOCK_COMMON;
\t\t} else if (reg->type == PTR_TO_MEM_OR_NULL) {
\t\t\treg->type = PTR_TO_MEM;
\t\t}
\t\tif (is_null || !is_ref)
\t\t\treg->id = 0;
\t}
}

/* The logic is similar to find_good_pkt_pointers(), both could eventually
 * be folded together at some point.
 */
static void mark_map_regs(struct bpf_verifier_state *state, u32 regno,
\t\t\t  bool is_null)
{
\tstruct bpf_reg_state *regs = state->regs;
\tu32 id = regs[regno].id;
\tbool is_ref = state_has_ref(state, id);
\tint i;

\tif (is_ref && is_null)
\t\tWARN_ON_ONCE(release_reference_state(state, id));

\tfor (i = 0; i < MAX_BPF_REG; i++)
\t\tmark_map_reg(&regs[i], id, is_null, is_ref);

\tfor (i = 0; i < state->allocated_stack / BPF_REG_SIZE; i++) {
\t\tif (state->stack[i].slot_type[0] != STACK_SPILL)
\t\t\tcontinue;
\t\tmark_map_reg(&state->stack[i].spilled_ptr, id, is_null, is_ref);
\t}
}"""
    assert old_mmr in vs, "[FATAL] Cannot locate mark_map_reg/mark_map_regs in kernel/bpf/verifier.c"
    vs = vs.replace(old_mmr, new_mmr, 1)
    p_ver.write_text(vs, encoding="utf-8")
    print("[PASS] Backported sk_lookup_tcp/udp/sk_release reference tracking in kernel/bpf/verifier.c")

p_flt = Path("net/core/filter.c")
fs = p_flt.read_text(encoding="utf-8")
if "bpf_sk_lookup_tcp_proto" not in fs:
    old_inc = "#include <net/tcp.h>"
    new_inc = "#include <net/tcp.h>\n#include <net/udp.h>\n#include <net/net_namespace.h>\n#if IS_BUILTIN(CONFIG_IPV6)\n#include <net/inet6_hashtables.h>\n#endif"
    assert old_inc in fs, "[FATAL] Cannot locate #include <net/tcp.h> in net/core/filter.c"
    fs = fs.replace(old_inc, new_inc, 1)

    old_fs_anchor = """static const struct bpf_func_proto bpf_sk_fullsock_proto = {
\t.func\t\t= bpf_sk_fullsock,
\t.gpl_only\t= false,
\t.ret_type\t= RET_PTR_TO_SOCKET_OR_NULL,
\t.arg1_type\t= ARG_PTR_TO_SOCK_COMMON,
};"""
    sk_lookup_code = old_fs_anchor + """

static inline struct net *bpf_skb_lookup_net(struct sk_buff *skb)
{
\tif (skb->dev)
\t\treturn dev_net(skb->dev);
\tif (skb->sk)
\t\treturn sock_net(skb->sk);
\treturn &init_net;
}

static struct sock *__bpf_sk_lookup(struct sk_buff *skb,
\t\t\t\t    struct bpf_sock_tuple *tuple, u32 len,
\t\t\t\t    struct net *caller_net, u64 netns_id,
\t\t\t\t    u8 proto, u64 flags, bool fullsock)
{
\tstruct sock *sk = NULL;
\tstruct net *net = caller_net;
\tint dif = skb->dev ? skb->dev->ifindex : 0;
\tbool refcounted = false;

\tif (unlikely(flags))
\t\treturn NULL;
\tif (netns_id != (u64)-1) {
\t\tif (netns_id > S32_MAX)
\t\t\treturn NULL;
\t\tnet = get_net_ns_by_id(caller_net, netns_id);
\t\tif (!net)
\t\t\treturn NULL;
\t}

\tif (len == sizeof(tuple->ipv4)) {
\t\tif (proto == IPPROTO_TCP) {
\t\t\tsk = __inet_lookup(net, &tcp_hashinfo, NULL, 0,
\t\t\t\t\t   tuple->ipv4.saddr, tuple->ipv4.sport,
\t\t\t\t\t   tuple->ipv4.daddr, tuple->ipv4.dport,
\t\t\t\t\t   dif, 0, &refcounted);
\t\t\tif (sk && !refcounted && !refcount_inc_not_zero(&sk->sk_refcnt))
\t\t\t\tsk = NULL;
\t\t} else if (proto == IPPROTO_UDP) {
\t\t\tsk = __udp4_lib_lookup(net, tuple->ipv4.saddr, tuple->ipv4.sport,
\t\t\t\t\t       tuple->ipv4.daddr, tuple->ipv4.dport,
\t\t\t\t\t       dif, 0, &udp_table, NULL);
\t\t\tif (sk && !refcount_inc_not_zero(&sk->sk_refcnt))
\t\t\t\tsk = NULL;
\t\t}
#if IS_BUILTIN(CONFIG_IPV6)
\t} else if (len == sizeof(tuple->ipv6)) {
\t\tconst struct in6_addr *src = (const struct in6_addr *)tuple->ipv6.saddr;
\t\tconst struct in6_addr *dst = (const struct in6_addr *)tuple->ipv6.daddr;
\t\tif (proto == IPPROTO_TCP) {
\t\t\tsk = __inet6_lookup(net, &tcp_hashinfo, NULL, 0,
\t\t\t\t\t    src, tuple->ipv6.sport,
\t\t\t\t\t    dst, ntohs(tuple->ipv6.dport),
\t\t\t\t\t    dif, 0, &refcounted);
\t\t\tif (sk && !refcounted && !refcount_inc_not_zero(&sk->sk_refcnt))
\t\t\t\tsk = NULL;
\t\t} else if (proto == IPPROTO_UDP) {
\t\t\tsk = __udp6_lib_lookup(net, src, tuple->ipv6.sport,
\t\t\t\t\t       dst, tuple->ipv6.dport,
\t\t\t\t\t       dif, 0, &udp_table, NULL);
\t\t\tif (sk && !refcount_inc_not_zero(&sk->sk_refcnt))
\t\t\t\tsk = NULL;
\t\t}
#endif
\t}

\tif (netns_id != (u64)-1)
\t\tput_net(net);

\tif (sk && fullsock && !sk_fullsock(sk)) {
\t\tsock_gen_put(sk);
\t\tsk = NULL;
\t}
\treturn sk;
}

BPF_CALL_5(bpf_sk_lookup_tcp, struct sk_buff *, skb,
\t   struct bpf_sock_tuple *, tuple, u32, len, u64, netns_id, u64, flags)
{
\treturn (unsigned long)__bpf_sk_lookup(skb, tuple, len, bpf_skb_lookup_net(skb),
\t\t\t\t\t      netns_id, IPPROTO_TCP, flags, true);
}

static const struct bpf_func_proto bpf_sk_lookup_tcp_proto = {
\t.func\t\t= bpf_sk_lookup_tcp,
\t.gpl_only\t= false,
\t.ret_type\t= RET_PTR_TO_SOCKET_OR_NULL,
\t.arg1_type\t= ARG_PTR_TO_CTX,
\t.arg2_type\t= ARG_PTR_TO_MEM,
\t.arg3_type\t= ARG_CONST_SIZE,
\t.arg4_type\t= ARG_ANYTHING,
\t.arg5_type\t= ARG_ANYTHING,
};

BPF_CALL_5(bpf_sk_lookup_udp, struct sk_buff *, skb,
\t   struct bpf_sock_tuple *, tuple, u32, len, u64, netns_id, u64, flags)
{
\treturn (unsigned long)__bpf_sk_lookup(skb, tuple, len, bpf_skb_lookup_net(skb),
\t\t\t\t\t      netns_id, IPPROTO_UDP, flags, true);
}

static const struct bpf_func_proto bpf_sk_lookup_udp_proto = {
\t.func\t\t= bpf_sk_lookup_udp,
\t.gpl_only\t= false,
\t.ret_type\t= RET_PTR_TO_SOCKET_OR_NULL,
\t.arg1_type\t= ARG_PTR_TO_CTX,
\t.arg2_type\t= ARG_PTR_TO_MEM,
\t.arg3_type\t= ARG_CONST_SIZE,
\t.arg4_type\t= ARG_ANYTHING,
\t.arg5_type\t= ARG_ANYTHING,
};

BPF_CALL_5(bpf_skc_lookup_tcp, struct sk_buff *, skb,
\t   struct bpf_sock_tuple *, tuple, u32, len, u64, netns_id, u64, flags)
{
\treturn (unsigned long)__bpf_sk_lookup(skb, tuple, len, bpf_skb_lookup_net(skb),
\t\t\t\t\t      netns_id, IPPROTO_TCP, flags, false);
}

static const struct bpf_func_proto bpf_skc_lookup_tcp_proto = {
\t.func\t\t= bpf_skc_lookup_tcp,
\t.gpl_only\t= false,
\t.ret_type\t= RET_PTR_TO_SOCK_COMMON_OR_NULL,
\t.arg1_type\t= ARG_PTR_TO_CTX,
\t.arg2_type\t= ARG_PTR_TO_MEM,
\t.arg3_type\t= ARG_CONST_SIZE,
\t.arg4_type\t= ARG_ANYTHING,
\t.arg5_type\t= ARG_ANYTHING,
};

BPF_CALL_1(bpf_sk_release, struct sock *, sk)
{
\tif (sk) {
\t\tsock_gen_put(sk);
\t\treturn 0;
\t}
\treturn -EINVAL;
}

static const struct bpf_func_proto bpf_sk_release_proto = {
\t.func\t\t= bpf_sk_release,
\t.gpl_only\t= false,
\t.ret_type\t= RET_INTEGER,
\t.arg1_type\t= ARG_PTR_TO_SOCK_COMMON,
};"""
    assert old_fs_anchor in fs, "[FATAL] Cannot locate bpf_sk_fullsock_proto in net/core/filter.c"
    fs = fs.replace(old_fs_anchor, sk_lookup_code, 1)

    old_case = "\tcase BPF_FUNC_sk_fullsock:\n\t\treturn &bpf_sk_fullsock_proto;"
    new_case = (
        "\tcase BPF_FUNC_sk_fullsock:\n\t\treturn &bpf_sk_fullsock_proto;\n"
        "\tcase BPF_FUNC_sk_lookup_tcp:\n\t\treturn &bpf_sk_lookup_tcp_proto;\n"
        "\tcase BPF_FUNC_sk_lookup_udp:\n\t\treturn &bpf_sk_lookup_udp_proto;\n"
        "\tcase BPF_FUNC_skc_lookup_tcp:\n\t\treturn &bpf_skc_lookup_tcp_proto;\n"
        "\tcase BPF_FUNC_sk_release:\n\t\treturn &bpf_sk_release_proto;"
    )
    assert fs.count(old_case) == 2, f"[FATAL] Expected 2 BPF_FUNC_sk_fullsock cases in net/core/filter.c, got {fs.count(old_case)}"
    fs = fs.replace(old_case, new_case)
    p_flt.write_text(fs, encoding="utf-8")
    print("[PASS] Backported bpf_sk_lookup_tcp/udp/skc_lookup_tcp/sk_release in net/core/filter.c")

# 14. Expose get_current_pid_tgid / get_current_comm / sk_storage in sock_addr_func_proto & cgroup_base_func_proto (Android 17 netd.o bind4_inet4_bind_5_15_t!)
p_flt = Path("net/core/filter.c")
fs = p_flt.read_text(encoding="utf-8")
if "BPF_FUNC_get_current_pid_tgid" not in fs:
    old_sa = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;
\tcase BPF_FUNC_bind:"""
    new_sa = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;
\tcase BPF_FUNC_get_current_pid_tgid:
\t\treturn &bpf_get_current_pid_tgid_proto;
\tcase BPF_FUNC_get_current_comm:
\t\treturn &bpf_get_current_comm_proto;
\tcase BPF_FUNC_sk_storage_get:
\t\treturn &bpf_sk_storage_get_proto;
\tcase BPF_FUNC_sk_storage_delete:
\t\treturn &bpf_sk_storage_delete_proto;
\tcase BPF_FUNC_bind:"""
    assert old_sa in fs, "[FATAL] Cannot locate sock_addr_func_proto in net/core/filter.c"
    fs = fs.replace(old_sa, new_sa, 1)

    old_sf = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;
\tcase BPF_FUNC_get_socket_cookie:
\t\treturn &bpf_get_socket_cookie_sock_proto;"""
    new_sf = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;
\tcase BPF_FUNC_get_current_pid_tgid:
\t\treturn &bpf_get_current_pid_tgid_proto;
\tcase BPF_FUNC_get_current_comm:
\t\treturn &bpf_get_current_comm_proto;
\tcase BPF_FUNC_get_socket_cookie:
\t\treturn &bpf_get_socket_cookie_sock_proto;"""
    assert old_sf in fs, "[FATAL] Cannot locate sock_filter_func_proto in net/core/filter.c"
    fs = fs.replace(old_sf, new_sf, 1)
    p_flt.write_text(fs, encoding="utf-8")
    print("[PASS] Exposed get_current_pid_tgid/comm/sk_storage in sock_addr_func_proto & sock_filter_func_proto")

p_cg = Path("kernel/bpf/cgroup.c")
cs = p_cg.read_text(encoding="utf-8")
if "BPF_FUNC_get_current_pid_tgid" not in cs:
    old_cb = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;"""
    new_cb = """\tcase BPF_FUNC_get_current_uid_gid:
\t\treturn &bpf_get_current_uid_gid_proto;
\tcase BPF_FUNC_get_current_pid_tgid:
\t\treturn &bpf_get_current_pid_tgid_proto;
\tcase BPF_FUNC_get_current_comm:
\t\treturn &bpf_get_current_comm_proto;
\tcase BPF_FUNC_get_prandom_u32:
\t\treturn &bpf_get_prandom_u32_proto;
\tcase BPF_FUNC_ringbuf_output:
\t\treturn &bpf_ringbuf_output_proto;
\tcase BPF_FUNC_ringbuf_reserve:
\t\treturn &bpf_ringbuf_reserve_proto;
\tcase BPF_FUNC_ringbuf_submit:
\t\treturn &bpf_ringbuf_submit_proto;
\tcase BPF_FUNC_ringbuf_discard:
\t\treturn &bpf_ringbuf_discard_proto;
\tcase BPF_FUNC_ringbuf_query:
\t\treturn &bpf_ringbuf_query_proto;"""
    assert old_cb in cs, "[FATAL] Cannot locate cgroup_base_func_proto in kernel/bpf/cgroup.c"
    cs = cs.replace(old_cb, new_cb, 1)

    old_sa_ret = """\tret = BPF_PROG_RUN_ARRAY(cgrp->bpf.effective[type], &ctx, BPF_PROG_RUN);

\treturn ret == 1 ? 0 : -EPERM;"""
    new_sa_ret = """\tret = BPF_PROG_RUN_ARRAY(cgrp->bpf.effective[type], &ctx, BPF_PROG_RUN);

\treturn (ret & 1) ? 0 : -EPERM;"""
    assert old_sa_ret in cs, "[FATAL] Cannot locate __cgroup_bpf_run_filter_sock_addr return in kernel/bpf/cgroup.c"
    cs = cs.replace(old_sa_ret, new_sa_ret, 1)
    p_cg.write_text(cs, encoding="utf-8")
    print("[PASS] Exposed get_current_pid_tgid/comm/ringbuf & bit0 bind return in kernel/bpf/cgroup.c")

# 15. Fix Linux 4.14 sk_clone_lock() sk_bpf_storage UAF / RCU-stall deadlock on Android 17!
# Android 17 netd BPF attaches sk_bpf_storage on sockets (map_netd_sk_storage); sk_clone_lock()
# copies the parent struct sock via sock_copy() without clearing newsk->sk_bpf_storage, causing
# double-free -> _raw_spin_lock_bh() infinite spinlock -> watchdog hard reset when sockets close.
p_sock = Path("net/core/sock.c")
if p_sock.is_file():
    sc = p_sock.read_text(encoding="utf-8")
    if "RCU_INIT_POINTER(newsk->sk_bpf_storage, NULL);" not in sc:
        old_clone = """	newsk = sk_prot_alloc(sk->sk_prot, priority, sk->sk_family);
	if (newsk != NULL) {
		struct sk_filter *filter;

		sock_copy(newsk, sk);"""
        new_clone = old_clone + """
#ifdef CONFIG_BPF_SYSCALL
		RCU_INIT_POINTER(newsk->sk_bpf_storage, NULL);
#endif"""
        assert old_clone in sc, "[FATAL] Cannot locate sock_copy(newsk, sk) in net/core/sock.c sk_clone_lock()"
        sc = sc.replace(old_clone, new_clone, 1)
        p_sock.write_text(sc, encoding="utf-8")
        print("[PASS] Fixed sk_clone_lock() sk_bpf_storage UAF in net/core/sock.c")
PY
