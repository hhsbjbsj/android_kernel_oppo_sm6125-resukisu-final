#!/usr/bin/env python3
"""Stage OPPO PCHM30 (SM6125, board 19021) DTS and GKI 6.12 config fragment onto ACK android16-6.12-lts."""

from __future__ import annotations

import argparse
import re
import shutil
from pathlib import Path


def stage_dts(kernel_dir: Path, dts_src: Path, reports_dir: Path) -> None:
    qcom_dts = kernel_dir / "arch/arm64/boot/dts/qcom"
    if not (qcom_dts / "sm6125.dtsi").is_file():
        raise SystemExit(f"[FATAL] Native sm6125.dtsi not found in {qcom_dts}")
    if not (qcom_dts / "pm6125.dtsi").is_file():
        raise SystemExit(f"[FATAL] Native pm6125.dtsi not found in {qcom_dts}")

    dest_dts = qcom_dts / "sm6125-oppo-pchm30.dts"
    shutil.copy2(dts_src, dest_dts)

    makefile = qcom_dts / "Makefile"
    mk_text = makefile.read_text(encoding="utf-8")
    entry = "dtb-$(CONFIG_ARCH_QCOM)\t+= sm6125-oppo-pchm30.dtb"
    if "sm6125-oppo-pchm30.dtb" not in mk_text:
        makefile.write_text(mk_text.rstrip() + "\n" + entry + "\n", encoding="utf-8")

    # Record available SM6125 node labels from sm6125.dtsi for Stage 2 hardware bring-up
    sm6125_text = (qcom_dts / "sm6125.dtsi").read_text(encoding="utf-8")
    labels = sorted(set(re.findall(r"(?m)^\s*([a-zA-Z0-9_]+):\s+[a-zA-Z0-9_,-]+@", sm6125_text)))
    reports_dir.mkdir(parents=True, exist_ok=True)
    (reports_dir / "sm6125-dtsi-labels.txt").write_text("\n".join(labels) + "\n", encoding="utf-8")
    print(f"[PASS] Staged {dest_dts} and cataloged {len(labels)} native sm6125.dtsi labels")


def stage_config_fragment(kernel_dir: Path, fragment_src: Path, disable_slow_gki_opts: bool) -> Path:
    # Promote db845c_gki.fragment =m -> =y so single-boot.img PCHM30 has no unmet =m parent deps
    db845c = kernel_dir / "arch/arm64/configs/db845c_gki.fragment"
    if db845c.is_file():
        promoted_lines = []
        promoted_cnt = 0
        for line in db845c.read_text(encoding="utf-8").splitlines():
            if re.fullmatch(r"CONFIG_[A-Z0-9_]+=m", line):
                line = line[:-2] + "=y"
                promoted_cnt += 1
            promoted_lines.append(line)
        db845c_builtin = kernel_dir / "arch/arm64/configs/db845c_gki_builtin.fragment"
        db845c_builtin.write_text("\n".join(promoted_lines) + "\n", encoding="utf-8")
        print(f"[PASS] Promoted {promoted_cnt} db845c_gki.fragment entries from =m to =y")

    dest = kernel_dir / "arch/arm64/configs/pchm30_612_gki.fragment"
    text = fragment_src.read_text(encoding="utf-8")
    if disable_slow_gki_opts:
        text += (
            "\n# --- Stage 1/2 Fast-Iteration Overrides (re-enable LTO/DWARF5/BTF with pahole>=1.27 in Stage 5) ---\n"
            "CONFIG_LTO_NONE=y\n"
            "# CONFIG_LTO_CLANG_THIN is not set\n"
            "# CONFIG_LTO_CLANG_FULL is not set\n"
            "# CONFIG_RUST is not set\n"
            "# CONFIG_CFI is not set\n"
            "# CONFIG_CFI_CLANG is not set\n"
            "# CONFIG_SHADOW_CALL_STACK is not set\n"
            "# CONFIG_UNWIND_PATCH_PAC_INTO_SCS is not set\n"
            "# CONFIG_UBSAN is not set\n"
            "# CONFIG_UBSAN_TRAP is not set\n"
            "# CONFIG_KASAN is not set\n"
            "# CONFIG_KASAN_HW_TAGS is not set\n"
            "CONFIG_DEBUG_INFO_NONE=y\n"
            "# CONFIG_DEBUG_INFO_DWARF5 is not set\n"
            "# CONFIG_DEBUG_INFO_DWARF4 is not set\n"
            "# CONFIG_DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT is not set\n"
            "# CONFIG_DEBUG_INFO_BTF is not set\n"
            "# CONFIG_PAHOLE_HAS_SPLIT_BTF is not set\n"
        )
    dest.write_text(text, encoding="utf-8")
    print(f"[PASS] Staged config fragment: {dest}")
    return dest


def main() -> None:
    parser = argparse.ArgumentParser(description="Stage PCHM30 GKI 6.12 DTS and config fragment")
    parser.add_argument("--kernel-dir", type=Path, required=True)
    parser.add_argument("--dts-src", type=Path, required=True)
    parser.add_argument("--fragment-src", type=Path, required=True)
    parser.add_argument("--reports-dir", type=Path, required=True)
    parser.add_argument("--fast-bringup", action="store_true", default=True)
    args = parser.parse_args()

    stage_dts(args.kernel_dir, args.dts_src, args.reports_dir)
    stage_config_fragment(args.kernel_dir, args.fragment_src, args.fast_bringup)


if __name__ == "__main__":
    main()
