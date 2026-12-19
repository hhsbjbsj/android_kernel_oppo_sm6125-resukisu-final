#!/usr/bin/env python3
"""Add harmless OPPO fstab mount-option compatibility (async_discard, defrag=*) to Linux 6.12 fs/ext4/super.c.

PCHM30's /vendor/etc/fstab.qcom mounts /data with 'async_discard,defrag=on'.
Without this tiny compat patch, mainline 6.12 ext4 rejects mounting /data.
"""

from __future__ import annotations

import argparse
from pathlib import Path


def patch_ext4_super(kernel_dir: Path) -> None:
    p = kernel_dir / "fs/ext4/super.c"
    text = p.read_text(encoding="utf-8")

    if "Opt_oppo_defrag" in text:
        print("[SKIP] OPPO ext4 mount compat already present in fs/ext4/super.c")
        return

    # 1. Add enum entry
    enum_target = "\tOpt_discard, Opt_nodiscard,"
    enum_repl = "\tOpt_discard, Opt_nodiscard, Opt_oppo_defrag,"
    if enum_target not in text:
        raise SystemExit("[FATAL] Could not locate Opt_discard enum in fs/ext4/super.c")
    text = text.replace(enum_target, enum_repl, 1)

    # 2. Add fsparam_spec entries (async_discard -> Opt_discard, defrag=* -> Opt_oppo_defrag)
    spec_target = '\tfsparam_flag\t("discard",\t\tOpt_discard),'
    spec_repl = (
        '\tfsparam_flag\t("discard",\t\tOpt_discard),\n'
        '\tfsparam_flag\t("async_discard",\tOpt_discard),\n'
        '\tfsparam_string\t("defrag",\t\tOpt_oppo_defrag),'
    )
    if spec_target not in text:
        raise SystemExit("[FATAL] Could not locate fsparam_flag discard in fs/ext4/super.c")
    text = text.replace(spec_target, spec_repl, 1)

    # 3. Handle Opt_oppo_defrag cleanly in ext4_mount_opts table (no-op flag=0)
    tbl_target = "\t{Opt_discard, EXT4_MOUNT_DISCARD, MOPT_SET},"
    tbl_repl = (
        "\t{Opt_discard, EXT4_MOUNT_DISCARD, MOPT_SET},\n"
        "\t{Opt_oppo_defrag, 0, MOPT_SET},"
    )
    if tbl_target not in text:
        raise SystemExit("[FATAL] Could not locate ext4_mount_opts Opt_discard entry in fs/ext4/super.c")
    text = text.replace(tbl_target, tbl_repl, 1)

    p.write_text(text, encoding="utf-8")
    print("[PASS] Applied OPPO ext4 fstab compat (async_discard + defrag=*) to fs/ext4/super.c")


def patch_msm_syncobj_timeline(kernel_dir: Path) -> None:
    p = kernel_dir / "drivers/gpu/drm/msm/msm_drv.c"
    text = p.read_text(encoding="utf-8")
    if "DRIVER_SYNCOBJ_TIMELINE" in text:
        print("[SKIP] DRIVER_SYNCOBJ_TIMELINE already present in drivers/gpu/drm/msm/msm_drv.c")
        return
    target = "DRIVER_SYNCOBJ,"
    repl = "DRIVER_SYNCOBJ |\n\t\t\t\tDRIVER_SYNCOBJ_TIMELINE,"
    if target not in text:
        raise SystemExit("[FATAL] Could not locate DRIVER_SYNCOBJ in drivers/gpu/drm/msm/msm_drv.c")
    text = text.replace(target, repl, 1)
    p.write_text(text, encoding="utf-8")
    print("[PASS] Enabled DRIVER_SYNCOBJ_TIMELINE in drivers/gpu/drm/msm/msm_drv.c")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel-dir", type=Path, required=True)
    args = ap.parse_args()
    patch_ext4_super(args.kernel_dir)
    patch_msm_syncobj_timeline(args.kernel_dir)


if __name__ == "__main__":
    main()
