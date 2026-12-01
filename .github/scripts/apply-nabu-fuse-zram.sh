#!/usr/bin/env bash
# Port AOSP standard FUSE Passthrough (fs/fuse/passthrough.c) from
# hhsbjbsj/android_kernel_xiaomi_nabu (4.14.336) to PCHM30 sm6125 (4.14.180),
# disable conflicting legacy OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT, and enable
# CONFIG_ZRAM_WRITEBACK=y for Android 15 / ColorOS 15 storage & memory workloads.
set -Eeuo pipefail

KERNEL_DIR="${KERNEL_DIR:-$GITHUB_WORKSPACE/$KERNEL_REL}"
OUT_DIR="${OUT_DIR:-out-pchm30-a16-bpf}"
NABU_REPO="https://github.com/hhsbjbsj/android_kernel_xiaomi_nabu.git"
NABU_COMMIT="b5754b9385cdc61cb604f78d0a8d06c1e2d70089"
export NABU_FUSE_ZRAM_PROOF="${GITHUB_WORKSPACE:-.}/nabu-fuse-zram-proof.txt"

cd "$KERNEL_DIR"

echo '===== PORT FUSE PASSTHROUGH FROM NABU + ENABLE ZRAM_WRITEBACK ====='
echo "kernel_dir=$KERNEL_DIR"
echo "out_dir=$OUT_DIR"
echo "nabu_commit=$NABU_COMMIT"

TMP_NABU="$(mktemp -d "${TMPDIR:-/tmp}/nabu-fuse.XXXXXX")"
trap 'rm -rf "$TMP_NABU"' EXIT

git clone --no-checkout --depth=1 --filter=blob:none "$NABU_REPO" "$TMP_NABU"
git -C "$TMP_NABU" sparse-checkout init --no-cone
git -C "$TMP_NABU" sparse-checkout set fs/fuse/passthrough.c
git -C "$TMP_NABU" fetch --no-tags --depth=1 origin "$NABU_COMMIT"
git -C "$TMP_NABU" checkout --force "$NABU_COMMIT"

ACTUAL_NABU_SHA="$(git -C "$TMP_NABU" rev-parse HEAD)"
if [ "$ACTUAL_NABU_SHA" != "$NABU_COMMIT" ]; then
  echo "[FATAL] nabu commit mismatch: expected $NABU_COMMIT got $ACTUAL_NABU_SHA"
  exit 1
fi

cp -f "$TMP_NABU/fs/fuse/passthrough.c" fs/fuse/passthrough.c

python3 -u - <<'PY'
from pathlib import Path
import os

proof = [
    "fuse_passthrough_source=hhsbjbsj/android_kernel_xiaomi_nabu",
    "fuse_passthrough_commit=b5754b9385cdc61cb604f78d0a8d06c1e2d70089",
]

def replace_once(path: str, old: str, new: str, guard=None) -> None:
    p = Path(path)
    s = p.read_text(encoding="utf-8")
    if guard and guard in s:
        return
    if old not in s:
        raise SystemExit(f"[FATAL] marker not found in {path}: {old!r}")
    p.write_text(s.replace(old, new, 1), encoding="utf-8")

# 1. fs/fuse/passthrough.c: 4.14.180 uses struct timespec (not timespec64) on inode i_mtime/i_ctime
replace_once(
    "fs/fuse/passthrough.c",
    "\tif ((!timespec64_equal(&dst_inode->i_mtime, &src_inode->i_mtime) ||\n"
    "\t     !timespec64_equal(&dst_inode->i_ctime, &src_inode->i_ctime))) {\n",
    "\tif ((!timespec_equal(&dst_inode->i_mtime, &src_inode->i_mtime) ||\n"
    "\t     !timespec_equal(&dst_inode->i_ctime, &src_inode->i_ctime))) {\n",
    guard="timespec_equal(&dst_inode->i_mtime",
)
# Also prevent fd leak on passthrough_open error paths
replace_once(
    "fs/fuse/passthrough.c",
    "\tif (!passthrough_filp->f_op->read_iter ||\n"
    "\t    !passthrough_filp->f_op->write_iter) {\n"
    "\t\tpr_err(\"FUSE: passthrough file misses file operations.\\n\");\n"
    "\t\treturn -EBADF;\n"
    "\t}\n\n"
    "\tpassthrough = kmalloc(sizeof(struct fuse_passthrough), GFP_KERNEL);\n"
    "\tif (!passthrough)\n"
    "\t\treturn -ENOMEM;\n",
    "\tif (!passthrough_filp->f_op->read_iter ||\n"
    "\t    !passthrough_filp->f_op->write_iter) {\n"
    "\t\tpr_err(\"FUSE: passthrough file misses file operations.\\n\");\n"
    "\t\tfput(passthrough_filp);\n"
    "\t\treturn -EBADF;\n"
    "\t}\n\n"
    "\tpassthrough = kmalloc(sizeof(struct fuse_passthrough), GFP_KERNEL);\n"
    "\tif (!passthrough) {\n"
    "\t\tfput(passthrough_filp);\n"
    "\t\treturn -ENOMEM;\n"
    "\t}\n",
    guard="fput(passthrough_filp);\n\t\treturn -EBADF;",
)
replace_once(
    "fs/fuse/passthrough.c",
    "\tif (ifl & IOCB_APPEND)\n"
    "\t\tflags |= RWF_APPEND;\n",
    "#ifdef RWF_APPEND\n"
    "\tif (ifl & IOCB_APPEND)\n"
    "\t\tflags |= RWF_APPEND;\n"
    "#endif\n",
    guard="#ifdef RWF_APPEND",
)
proof.append("passthrough_c_compat=applied")

# 2. fs/fuse/Makefile: compile passthrough.o into fuse.o
replace_once(
    "fs/fuse/Makefile",
    "fuse-objs := dev.o dir.o file.o inode.o control.o xattr.o acl.o\n",
    "fuse-objs := dev.o dir.o file.o inode.o control.o xattr.o acl.o\n"
    "fuse-objs += passthrough.o\n",
    guard="passthrough.o",
)

# 3. include/uapi/linux/fuse.h: FUSE_PASSTHROUGH, passthrough_fh, FUSE_DEV_IOC_PASSTHROUGH_OPEN
replace_once(
    "include/uapi/linux/fuse.h",
    "#define FUSE_ABORT_ERROR\t(1 << 21)\n",
    "#define FUSE_ABORT_ERROR\t(1 << 21)\n#define FUSE_PASSTHROUGH\t(1 << 31)\n",
    guard="FUSE_PASSTHROUGH",
)
replace_once(
    "include/uapi/linux/fuse.h",
    "struct fuse_open_out {\n"
    "\tuint64_t\tfh;\n"
    "\tuint32_t\topen_flags;\n"
    "\tuint32_t\tpadding;\n"
    "};\n",
    "struct fuse_open_out {\n"
    "\tuint64_t\tfh;\n"
    "\tuint32_t\topen_flags;\n"
    "\tuint32_t\tpassthrough_fh;\n"
    "};\n",
    guard="passthrough_fh;",
)
replace_once(
    "include/uapi/linux/fuse.h",
    "#define FUSE_DEV_IOC_CLONE\t_IOR(229, 0, uint32_t)\n",
    "#define FUSE_DEV_IOC_CLONE\t_IOR(229, 0, uint32_t)\n"
    "#define FUSE_DEV_IOC_PASSTHROUGH_OPEN\t_IOW(229, 126, __u32)\n",
    guard="FUSE_DEV_IOC_PASSTHROUGH_OPEN",
)
proof.append("uapi_fuse_h=applied")

# 4. fs/fuse/fuse_i.h: struct fuse_passthrough, conn fields, prototypes
replace_once(
    "fs/fuse/fuse_i.h",
    "#include <linux/fs.h>\n",
    "#include <linux/fs.h>\n#include <linux/idr.h>\n",
    guard="<linux/idr.h>",
)
replace_once(
    "fs/fuse/fuse_i.h",
    "/** FUSE specific file data */\nstruct fuse_file {\n",
    "struct fuse_passthrough {\n"
    "\tstruct file *filp;\n"
    "\tstruct cred *cred;\n"
    "};\n\n"
    "/** FUSE specific file data */\nstruct fuse_file {\n",
    guard="struct fuse_passthrough {",
)
replace_once(
    "fs/fuse/fuse_i.h",
    "\t/** Entry on inode's write_files list */\n"
    "\tstruct list_head write_entry;\n",
    "\t/** Entry on inode's write_files list */\n"
    "\tstruct list_head write_entry;\n\n"
    "\t/** Container for data related to the passthrough functionality */\n"
    "\tstruct fuse_passthrough passthrough;\n",
    guard="struct fuse_passthrough passthrough;",
)
replace_once(
    "fs/fuse/fuse_i.h",
    "\t/** Allow other than the mounter user to access the filesystem ? */\n"
    "\tunsigned allow_other:1;\n",
    "\t/** Allow other than the mounter user to access the filesystem ? */\n"
    "\tunsigned allow_other:1;\n\n"
    "\t/** Passthrough mode for read/write IO */\n"
    "\tunsigned int passthrough:1;\n",
    guard="unsigned int passthrough:1;",
)
replace_once(
    "fs/fuse/fuse_i.h",
    "\t/** List of device instances belonging to this connection */\n"
    "\tstruct list_head devices;\n};\n",
    "\t/** List of device instances belonging to this connection */\n"
    "\tstruct list_head devices;\n\n"
    "\t/** IDR for passthrough requests */\n"
    "\tstruct idr passthrough_req;\n\n"
    "\t/** Protects passthrough_req */\n"
    "\tspinlock_t passthrough_req_lock;\n};\n",
    guard="struct idr passthrough_req;",
)
replace_once(
    "fs/fuse/fuse_i.h",
    "int fuse_set_acl(struct inode *inode, struct posix_acl *acl, int type);\n",
    "int fuse_set_acl(struct inode *inode, struct posix_acl *acl, int type);\n\n"
    "/* passthrough.c */\n"
    "int fuse_passthrough_open(struct fuse_dev *fud, u32 lower_fd);\n"
    "int fuse_passthrough_setup(struct fuse_conn *fc, struct fuse_file *ff,\n"
    "\t\t\t   struct fuse_open_out *openarg);\n"
    "void fuse_passthrough_release(struct fuse_passthrough *passthrough);\n"
    "ssize_t fuse_passthrough_read_iter(struct kiocb *iocb, struct iov_iter *to);\n"
    "ssize_t fuse_passthrough_write_iter(struct kiocb *iocb, struct iov_iter *from);\n"
    "ssize_t fuse_passthrough_mmap(struct file *file, struct vm_area_struct *vma);\n",
    guard="int fuse_passthrough_open(",
)
proof.append("fuse_i_h=applied")

# 5. fs/fuse/dev.c: handle FUSE_DEV_IOC_PASSTHROUGH_OPEN in fuse_dev_ioctl
replace_once(
    "fs/fuse/dev.c",
    "\t\t\t\tfput(old);\n"
    "\t\t\t}\n"
    "\t\t}\n"
    "\t}\n"
    "\treturn err;\n",
    "\t\t\t\tfput(old);\n"
    "\t\t\t}\n"
    "\t\t}\n"
    "\t} else if (cmd == FUSE_DEV_IOC_PASSTHROUGH_OPEN) {\n"
    "\t\t__u32 oldfd;\n"
    "\t\terr = -EFAULT;\n"
    "\t\tif (!get_user(oldfd, (__u32 __user *)arg)) {\n"
    "\t\t\tstruct fuse_dev *fud = fuse_get_dev(file);\n"
    "\t\t\terr = -EINVAL;\n"
    "\t\t\tif (fud)\n"
    "\t\t\t\terr = fuse_passthrough_open(fud, oldfd);\n"
    "\t\t}\n"
    "\t}\n"
    "\treturn err;\n",
    guard="FUSE_DEV_IOC_PASSTHROUGH_OPEN",
)
proof.append("fuse_dev_c=applied")

# 6. fs/fuse/inode.c: init/negotiate/free passthrough state
replace_once(
    "fs/fuse/inode.c",
    "\tspin_lock_init(&fc->lock);\n",
    "\tspin_lock_init(&fc->lock);\n"
    "\tspin_lock_init(&fc->passthrough_req_lock);\n"
    "\tidr_init(&fc->passthrough_req);\n",
    guard="idr_init(&fc->passthrough_req);",
)
replace_once(
    "fs/fuse/inode.c",
    "\t\t\t\tfc->posix_acl = 1;\n"
    "\t\t\t\tfc->sb->s_xattr = fuse_acl_xattr_handlers;\n"
    "\t\t\t}\n",
    "\t\t\t\tfc->posix_acl = 1;\n"
    "\t\t\t\tfc->sb->s_xattr = fuse_acl_xattr_handlers;\n"
    "\t\t\t}\n"
    "\t\t\tif (arg->flags & FUSE_PASSTHROUGH) {\n"
    "\t\t\t\tfc->passthrough = 1;\n"
    "\t\t\t\t/* Prevent further stacking */\n"
    "\t\t\t\tfc->sb->s_stack_depth =\n"
    "\t\t\t\t\tFILESYSTEM_MAX_STACK_DEPTH;\n"
    "\t\t\t}\n",
    guard="arg->flags & FUSE_PASSTHROUGH",
)
replace_once(
    "fs/fuse/inode.c",
    "#else\n"
    "\t\tFUSE_ABORT_ERROR;\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n",
    "#else\n"
    "\t\tFUSE_ABORT_ERROR | FUSE_PASSTHROUGH;\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n",
    guard="FUSE_ABORT_ERROR | FUSE_PASSTHROUGH;",
)
replace_once(
    "fs/fuse/inode.c",
    "static void fuse_free_conn(struct fuse_conn *fc)\n"
    "{\n"
    "\tWARN_ON(!list_empty(&fc->devices));\n"
    "\tkfree_rcu(fc, rcu);\n"
    "}\n",
    "static int free_fuse_passthrough(int id, void *p, void *data)\n"
    "{\n"
    "\tstruct fuse_passthrough *passthrough = (struct fuse_passthrough *)p;\n\n"
    "\tfuse_passthrough_release(passthrough);\n"
    "\tkfree(p);\n"
    "\treturn 0;\n"
    "}\n\n"
    "static void fuse_free_conn(struct fuse_conn *fc)\n"
    "{\n"
    "\tWARN_ON(!list_empty(&fc->devices));\n"
    "\tidr_for_each(&fc->passthrough_req, free_fuse_passthrough, NULL);\n"
    "\tidr_destroy(&fc->passthrough_req);\n"
    "\tkfree_rcu(fc, rcu);\n"
    "}\n",
    guard="free_fuse_passthrough",
)
proof.append("fuse_inode_c=applied")

# 7. fs/fuse/file.c: setup, release, read_iter, write_iter, mmap
replace_once(
    "fs/fuse/file.c",
    "\t\tif (!err) {\n"
    "\t\t\tff->fh = outarg.fh;\n"
    "\t\t\tff->open_flags = outarg.open_flags;\n",
    "\t\tif (!err) {\n"
    "\t\t\tff->fh = outarg.fh;\n"
    "\t\t\tff->open_flags = outarg.open_flags;\n"
    "\t\t\tfuse_passthrough_setup(fc, ff, &outarg);\n",
    guard="fuse_passthrough_setup(fc, ff, &outarg);",
)
replace_once(
    "fs/fuse/file.c",
    "\tfuse_shortcircuit_release(ff);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n"
    "\tfuse_prepare_release(ff, file->f_flags, opcode);\n",
    "\tfuse_shortcircuit_release(ff);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n"
    "\tfuse_passthrough_release(&ff->passthrough);\n"
    "\tfuse_prepare_release(ff, file->f_flags, opcode);\n",
    guard="fuse_passthrough_release(&ff->passthrough);",
)
replace_once(
    "fs/fuse/file.c",
    "#else\n"
    "\treturn generic_file_read_iter(iocb, to);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n",
    "#else\n"
    "\t{\n"
    "\t\tstruct fuse_file *ff = iocb->ki_filp->private_data;\n\n"
    "\t\tif (ff->passthrough.filp)\n"
    "\t\t\treturn fuse_passthrough_read_iter(iocb, to);\n"
    "\t}\n"
    "\treturn generic_file_read_iter(iocb, to);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n",
    guard="fuse_passthrough_read_iter(iocb, to);",
)
replace_once(
    "fs/fuse/file.c",
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n\n"
    "\tif (get_fuse_conn(inode)->writeback_cache) {\n",
    "#else\n"
    "\t{\n"
    "\t\tstruct fuse_file *ff = file->private_data;\n\n"
    "\t\tif (ff->passthrough.filp)\n"
    "\t\t\treturn fuse_passthrough_write_iter(iocb, from);\n"
    "\t}\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n\n"
    "\tif (get_fuse_conn(inode)->writeback_cache) {\n",
    guard="fuse_passthrough_write_iter(iocb, from);",
)
replace_once(
    "fs/fuse/file.c",
    "static int fuse_file_mmap(struct file *file, struct vm_area_struct *vma)\n"
    "{\n"
    "#ifdef CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT\n"
    "\tstruct fuse_file *ff = file->private_data;\n\n"
    "\tif (ff->rw_lower_file)\n"
    "\t\treturn fuse_shortcircuit_mmap(file, vma);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n",
    "static int fuse_file_mmap(struct file *file, struct vm_area_struct *vma)\n"
    "{\n"
    "\tstruct fuse_file *ff = file->private_data;\n\n"
    "#ifdef CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT\n"
    "\tif (ff->rw_lower_file)\n"
    "\t\treturn fuse_shortcircuit_mmap(file, vma);\n"
    "#endif /* CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT */\n"
    "\tif (ff->passthrough.filp)\n"
    "\t\treturn fuse_passthrough_mmap(file, vma);\n",
    guard="fuse_passthrough_mmap(file, vma);",
)
proof.append("fuse_file_c=applied")

# 8. fs/fuse/dir.c: setup passthrough on fuse_create_open
replace_once(
    "fs/fuse/dir.c",
    "\tff->fh = outopen.fh;\n"
    "\tff->nodeid = outentry.nodeid;\n"
    "\tff->open_flags = outopen.open_flags;\n",
    "\tff->fh = outopen.fh;\n"
    "\tff->nodeid = outentry.nodeid;\n"
    "\tff->open_flags = outopen.open_flags;\n"
    "\tfuse_passthrough_setup(fc, ff, &outopen);\n",
    guard="fuse_passthrough_setup(fc, ff, &outopen);",
)
proof.append("fuse_dir_c=applied")

Path(os.environ["NABU_FUSE_ZRAM_PROOF"]).write_text("\n".join(proof) + "\n", encoding="utf-8")
print("[PASS] FUSE Passthrough source hooks staged cleanly", flush=True)
PY

if [[ -n "${OUT_DIR:-}" && -f "$OUT_DIR/.config" && -x scripts/config ]]; then
  echo '===== Configure FUSE Passthrough (disable legacy shortcircuit) + ZRAM_WRITEBACK + SELINUX_DEVELOP ====='
  ./scripts/config --file "$OUT_DIR/.config" \
    -e FUSE_FS \
    -d OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT \
    -e ZRAM \
    -e ZRAM_WRITEBACK \
    -e SECURITY_SELINUX_DEVELOP
  grep -q '^CONFIG_FUSE_FS=y$' "$OUT_DIR/.config"
  ! grep -Eq '^CONFIG_OPLUS_FEATURE_FUSE_FS_SHORTCIRCUIT=[ym]$' "$OUT_DIR/.config"
  grep -q '^CONFIG_ZRAM_WRITEBACK=y$' "$OUT_DIR/.config"
  grep -q '^CONFIG_SECURITY_SELINUX_DEVELOP=y$' "$OUT_DIR/.config"
  echo 'fuse_shortcircuit=disabled' >> "$NABU_FUSE_ZRAM_PROOF"
  echo 'zram_writeback=staged' >> "$NABU_FUSE_ZRAM_PROOF"
  echo 'selinux_develop=enabled' >> "$NABU_FUSE_ZRAM_PROOF"
fi

cat "$NABU_FUSE_ZRAM_PROOF"
echo '[PASS] Nabu FUSE Passthrough + ZRAM_WRITEBACK staged'
