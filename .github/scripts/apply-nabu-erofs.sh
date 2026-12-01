#!/usr/bin/env bash
# Port mainline-backported EROFS filesystem + LZ4 1.9.x decompression from
# hhsbjbsj/android_kernel_xiaomi_nabu (Linux 4.14.336) to PCHM30 sm6125 (4.14.180).
#
# Preserves A-only ext4/f2fs boot compatibility untouched:
# - Does not alter struct radix_tree_root or global kernel ABI
# - Keeps CONFIG_EXT4_FS=y / CONFIG_F2FS_FS=y unchanged
# - Adds EROFS (xattr + POSIX ACL + SELinux security + LZ4 + pcpu hipri kthreads)
set -Eeuo pipefail

KERNEL_DIR="${KERNEL_DIR:-$GITHUB_WORKSPACE/$KERNEL_REL}"
OUT_DIR="${OUT_DIR:-out-pchm30-a16-bpf}"
NABU_REPO="https://github.com/hhsbjbsj/android_kernel_xiaomi_nabu.git"
NABU_COMMIT="b5754b9385cdc61cb604f78d0a8d06c1e2d70089"
export NABU_EROFS_PROOF="${GITHUB_WORKSPACE:-.}/nabu-erofs-proof.txt"

cd "$KERNEL_DIR"

echo '===== PORT EROFS + LZ4 DECOMPRESSOR FROM NABU (4.14) ====='
echo "kernel_dir=$KERNEL_DIR"
echo "out_dir=$OUT_DIR"
echo "nabu_commit=$NABU_COMMIT"

TMP_NABU="$(mktemp -d "${TMPDIR:-/tmp}/nabu-erofs.XXXXXX")"
trap 'rm -rf "$TMP_NABU"' EXIT

git clone --no-checkout --depth=1 --filter=blob:none "$NABU_REPO" "$TMP_NABU"
git -C "$TMP_NABU" sparse-checkout init --no-cone
git -C "$TMP_NABU" sparse-checkout set \
  fs/erofs \
  include/trace/events/erofs.h \
  lib/lz4 \
  include/linux/lz4.h
git -C "$TMP_NABU" fetch --no-tags --depth=1 origin "$NABU_COMMIT"
git -C "$TMP_NABU" checkout --force "$NABU_COMMIT"

ACTUAL_NABU_SHA="$(git -C "$TMP_NABU" rev-parse HEAD)"
if [ "$ACTUAL_NABU_SHA" != "$NABU_COMMIT" ]; then
  echo "[FATAL] nabu commit mismatch: expected $NABU_COMMIT got $ACTUAL_NABU_SHA"
  exit 1
fi

rm -rf fs/erofs
cp -a "$TMP_NABU/fs/erofs" fs/erofs
cp -f "$TMP_NABU/include/trace/events/erofs.h" include/trace/events/erofs.h

# Sync LZ4 1.9.x decompression/compression sources required by EROFS LZ4_0PADDING
# and in-place partial decompression, while keeping sm6125 lib/lz4/Makefile intact.
for lz4_file in lz4_decompress.c lz4defs.h lz4_compress.c lz4hc_compress.c; do
  cp -f "$TMP_NABU/lib/lz4/$lz4_file" "lib/lz4/$lz4_file"
done
cp -f "$TMP_NABU/include/linux/lz4.h" include/linux/lz4.h

python3 -u - <<'PY'
from pathlib import Path
import os
import re

proof = [
    "erofs_source=hhsbjbsj/android_kernel_xiaomi_nabu",
    "erofs_source_commit=b5754b9385cdc61cb604f78d0a8d06c1e2d70089",
]

def replace_once(path: str, old: str, new: str, guard=None) -> None:
    p = Path(path)
    s = p.read_text(encoding="utf-8")
    if guard and guard in s:
        return
    if old not in s:
        raise SystemExit(f"[FATAL] marker not found in {path}: {old!r}")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")

# 1. include/uapi/linux/magic.h: add EROFS_SUPER_MAGIC_V1
replace_once(
    "include/uapi/linux/magic.h",
    "#define F2FS_SUPER_MAGIC\t0xF2F52010\n",
    "#define F2FS_SUPER_MAGIC\t0xF2F52010\n#define EROFS_SUPER_MAGIC_V1\t0xE0F5E1E2\n",
    guard="EROFS_SUPER_MAGIC_V1",
)
proof.append("magic_h=applied")

# 2. fs/Kconfig & fs/Makefile: wire up fs/erofs
replace_once(
    "fs/Kconfig",
    'source "fs/exofs/Kconfig"\n',
    'source "fs/exofs/Kconfig"\nsource "fs/erofs/Kconfig"\n',
    guard='source "fs/erofs/Kconfig"',
)
replace_once(
    "fs/Makefile",
    "obj-$(CONFIG_EFIVAR_FS)\t\t+= efivarfs/\n",
    "obj-$(CONFIG_EFIVAR_FS)\t\t+= efivarfs/\nobj-$(CONFIG_EROFS_FS)\t\t+= erofs/\n",
    guard="CONFIG_EROFS_FS",
)
proof.append("kbuild_wiring=applied")

# 3. include/linux/lz4.h: keep LZ4_decompress_fast* / usingDict prototypes active
#    for legacy 4.14 callers (e.g. lib/decompress_unlz4.c).
lz4h_path = Path("include/linux/lz4.h")
lz4h = lz4h_path.read_text(encoding="utf-8")
lz4h_new = re.sub(r"^//(\t|int LZ4_)", r"\1", lz4h, flags=re.M)
if "int LZ4_decompress_fast(" not in lz4h_new:
    raise SystemExit("[FATAL] failed to restore LZ4_decompress_fast prototype in include/linux/lz4.h")
lz4h_path.write_text(lz4h_new, encoding="utf-8")
proof.append("lz4_19x_sync=applied")

# 4. fs/erofs/internal.h:
#    - add spinlock_t workstn_lock inside erofs_sb_info (avoids mutating radix_tree_root ABI)
#    - replace atomic_cond_read_relaxed with smp_cond_load_acquire (4.14.180 compat)
#    - provide attach_page_private / detach_page_private helpers locally
replace_once(
    "fs/erofs/internal.h",
    "\t/* the dedicated workstation for compression */\n"
    "\tstruct radix_tree_root workstn_tree;\n",
    "\t/* the dedicated workstation for compression */\n"
    "\tstruct radix_tree_root workstn_tree;\n"
    "\tspinlock_t workstn_lock;\n",
    guard="spinlock_t workstn_lock;",
)
replace_once(
    "fs/erofs/internal.h",
    "\treturn atomic_cond_read_relaxed(&grp->refcount,\n"
    "\t\t\t\t\tVAL != EROFS_LOCKED_MAGIC);\n",
    "\treturn smp_cond_load_acquire(&grp->refcount.counter,\n"
    "\t\t\t\t     VAL != EROFS_LOCKED_MAGIC);\n",
    guard="smp_cond_load_acquire(&grp->refcount.counter",
)
replace_once(
    "fs/erofs/internal.h",
    "#ifndef lru_to_page\n",
    "static inline void attach_page_private(struct page *page, void *data)\n"
    "{\n"
    "\tget_page(page);\n"
    "\tset_page_private(page, (unsigned long)data);\n"
    "\tSetPagePrivate(page);\n"
    "}\n\n"
    "static inline void *detach_page_private(struct page *page)\n"
    "{\n"
    "\tvoid *data = (void *)page_private(page);\n\n"
    "\tif (!PagePrivate(page))\n"
    "\t\treturn NULL;\n"
    "\tClearPagePrivate(page);\n"
    "\tset_page_private(page, 0);\n"
    "\tput_page(page);\n\n"
    "\treturn data;\n"
    "}\n\n"
    "#ifndef lru_to_page\n",
    guard="static inline void attach_page_private(",
)
proof.append("internal_h_compat=applied")

# 5. fs/erofs/super.c: initialize workstn_lock right next to workstn_tree
replace_once(
    "fs/erofs/super.c",
    "\tINIT_RADIX_TREE(&sbi->workstn_tree, GFP_ATOMIC);\n",
    "\tINIT_RADIX_TREE(&sbi->workstn_tree, GFP_ATOMIC);\n"
    "\tspin_lock_init(&sbi->workstn_lock);\n",
    guard="spin_lock_init(&sbi->workstn_lock);",
)
proof.append("super_c_workstn_lock=applied")

# 6. fs/erofs/utils.c: drop linux/xarray.h and lock sbi->workstn_lock directly
utils_path = Path("fs/erofs/utils.c")
utils_src = utils_path.read_text(encoding="utf-8")
utils_src = utils_src.replace("#include <linux/xarray.h>\n", "")
utils_src = utils_src.replace("xa_lock(&sbi->workstn_tree);", "spin_lock(&sbi->workstn_lock);")
utils_src = utils_src.replace("xa_unlock(&sbi->workstn_tree);", "spin_unlock(&sbi->workstn_lock);")
if "xa_lock" in utils_src or "xa_unlock" in utils_src or "xarray.h" in utils_src:
    raise SystemExit("[FATAL] leftover xarray reference in fs/erofs/utils.c")
if "spin_lock(&sbi->workstn_lock);" not in utils_src:
    raise SystemExit("[FATAL] failed to patch workstn_lock in fs/erofs/utils.c")
utils_path.write_text(utils_src, encoding="utf-8")
proof.append("utils_c_workstn_lock=applied")

# 7. fs/erofs/zdata.c: replace sched_set_fifo_low/sched_set_normal with sched_setscheduler_nocheck
replace_once(
    "fs/erofs/zdata.c",
    "#include <linux/cpuhotplug.h>\n",
    "#include <linux/cpuhotplug.h>\n#include <uapi/linux/sched/types.h>\n",
    guard="<uapi/linux/sched/types.h>",
)
replace_once(
    "fs/erofs/zdata.c",
    "\tif (IS_ENABLED(CONFIG_EROFS_FS_PCPU_KTHREAD_HIPRI))\n"
    "\t\tsched_set_fifo_low(worker->task);\n"
    "\telse\n"
    "\t\tsched_set_normal(worker->task, 0);\n",
    "\tif (IS_ENABLED(CONFIG_EROFS_FS_PCPU_KTHREAD_HIPRI)) {\n"
    "\t\tstruct sched_param param = { .sched_priority = 1 };\n"
    "\t\tsched_setscheduler_nocheck(worker->task, SCHED_FIFO, &param);\n"
    "\t} else {\n"
    "\t\tstruct sched_param param = { .sched_priority = 0 };\n"
    "\t\tsched_setscheduler_nocheck(worker->task, SCHED_NORMAL, &param);\n"
    "\t}\n",
    guard="sched_setscheduler_nocheck(worker->task",
)
replace_once(
    "fs/erofs/zdata.c",
    "\tif (!in_task() || in_serving_softirq() || irqs_disabled() ||\n"
    "\t    rcu_read_lock_any_held()) {\n",
    "\tif (!in_task() || in_serving_softirq() || irqs_disabled() ||\n"
    "\t    !preemptible()) {\n",
    guard="!preemptible()) {",
)
proof.append("zdata_c_sched_compat=applied")
proof.append("zdata_c_rcu_compat=applied")

Path(os.environ["NABU_EROFS_PROOF"]).write_text("\n".join(proof) + "\n", encoding="utf-8")
print("[PASS] EROFS + LZ4 source staging and 4.14.180 compatibility shims complete", flush=True)
PY

if [[ -n "${OUT_DIR:-}" && -f "$OUT_DIR/.config" && -x scripts/config ]]; then
  echo '===== Enable EROFS built-in with xattr/ACL/SELinux/LZ4/pcpu_kthread_hipri ====='
  ./scripts/config --file "$OUT_DIR/.config" \
    -e MISC_FILESYSTEMS \
    -e LIBCRC32C \
    -e LZ4_DECOMPRESS \
    -e EROFS_FS \
    -e EROFS_FS_XATTR \
    -e EROFS_FS_POSIX_ACL \
    -e EROFS_FS_SECURITY \
    -e EROFS_FS_ZIP \
    -e EROFS_FS_PCPU_KTHREAD \
    -e EROFS_FS_PCPU_KTHREAD_HIPRI \
    -d EROFS_FS_DEBUG
  grep -q '^CONFIG_EROFS_FS=y$' "$OUT_DIR/.config"
  grep -q '^CONFIG_EROFS_FS_SECURITY=y$' "$OUT_DIR/.config"
  grep -q '^CONFIG_EROFS_FS_ZIP=y$' "$OUT_DIR/.config"
  grep -q '^CONFIG_EROFS_FS_PCPU_KTHREAD_HIPRI=y$' "$OUT_DIR/.config"
  echo 'erofs_config=staged' >> "$NABU_EROFS_PROOF"
fi

cat "$NABU_EROFS_PROOF"
echo '[PASS] Nabu EROFS filesystem backport staged (A-only ext4/f2fs compatible)'
