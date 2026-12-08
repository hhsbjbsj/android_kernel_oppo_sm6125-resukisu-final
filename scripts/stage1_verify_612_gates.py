#!/usr/bin/env python3
"""Automated Stage 1 gate verification for PCHM30 Android GKI 6.12 bring-up."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path


REQUIRED_BUILTIN_PCHM30 = [
    "CONFIG_ARCH_QCOM",
    "CONFIG_PINCTRL_SM6125",
    "CONFIG_SM_GCC_6125",
    "CONFIG_SM_DISPCC_6125",
    "CONFIG_SM_GPUCC_6125",
    "CONFIG_QCOM_SMD_RPM",
    "CONFIG_QCOM_CLK_SMD_RPM",
    "CONFIG_REGULATOR_QCOM_SMD_RPM",
    "CONFIG_MMC_SDHCI_MSM",
    "CONFIG_SCSI_UFS_QCOM",
    "CONFIG_USB_DWC3_QCOM",
    "CONFIG_USB_CONFIGFS_F_FS",
    "CONFIG_DRM_MSM",
    "CONFIG_DRM_SIMPLEDRM",
    "CONFIG_ATH10K_SNOC",
    "CONFIG_PSTORE_RAM",
    "CONFIG_PSTORE_CONSOLE",
    "CONFIG_SECURITY_SELINUX_DEVELOP",
    "CONFIG_EROFS_FS",
    "CONFIG_FUSE_PASSTHROUGH",
    "CONFIG_ZRAM_WRITEBACK",
]


def parse_kconfig(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            k, v = line.split("=", 1)
            values[k] = v
        elif line.startswith("# CONFIG_") and line.endswith(" is not set"):
            values[line[2 : -len(" is not set")]] = "n"
    return values


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def fdtget(dtb: Path, fmt: str, node: str, prop: str) -> str:
    res = subprocess.run(
        ["fdtget", "-t", fmt, str(dtb), node, prop],
        check=True,
        capture_output=True,
        text=True,
    )
    return res.stdout.strip()


def main() -> None:
    parser = argparse.ArgumentParser(description="Verify PCHM30 GKI 6.12 Stage 1 gates")
    parser.add_argument("--target", choices=["laurel-reference", "pchm30"], required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--reports-dir", type=Path, required=True)
    parser.add_argument("--expected-version-prefix", default="6.12.")
    args = parser.parse_args()

    out = args.out_dir
    reports = args.reports_dir
    reports.mkdir(parents=True, exist_ok=True)
    errors: list[str] = []

    uts_path = out / "include/generated/utsrelease.h"
    if not uts_path.is_file():
        raise SystemExit(f"[FAIL] Missing {uts_path}")
    m = re.search(r'#define\s+UTS_RELEASE\s+"([^"]+)"', uts_path.read_text(encoding="utf-8"))
    uts_release = m.group(1) if m else ""
    if not uts_release.startswith(args.expected_version_prefix):
        errors.append(f"UTS_RELEASE mismatch: '{uts_release}' does not start with '{args.expected_version_prefix}'")

    image_raw = out / "arch/arm64/boot/Image"
    image_gz = out / "arch/arm64/boot/Image.gz"
    for art in (image_raw, image_gz):
        if not art.is_file() or art.stat().st_size < 4 * 1024 * 1024:
            errors.append(f"Missing or undersized kernel image: {art}")

    cfg_path = out / ".config"
    cfg = parse_kconfig(cfg_path)
    if args.target == "pchm30":
        for key in REQUIRED_BUILTIN_PCHM30:
            if cfg.get(key) != "y":
                errors.append(f"Expected {key}=y, got {cfg.get(key, 'missing')}")

    dtb_path = (
        out / "arch/arm64/boot/dts/qcom/sm6125-oppo-pchm30.dtb"
        if args.target == "pchm30"
        else out / "arch/arm64/boot/dts/qcom/sm6125-xiaomi-laurel-sprout.dtb"
    )
    dtb_info: dict[str, str] = {}
    if not dtb_path.is_file() or dtb_path.stat().st_size == 0:
        errors.append(f"Missing compiled DTB: {dtb_path}")
    else:
        compat = fdtget(dtb_path, "s", "/", "compatible")
        dtb_info = {
            "path": str(dtb_path),
            "sha256": sha256_file(dtb_path),
            "compatible": compat,
        }
        if "qcom,sm6125" not in compat:
            errors.append(f"DTB compatible missing qcom,sm6125: {compat}")
        if args.target == "pchm30":
            msm_id = fdtget(dtb_path, "u", "/", "qcom,msm-id")
            board_id = fdtget(dtb_path, "u", "/", "qcom,board-id")
            dtsi_no = fdtget(dtb_path, "u", "/", "oppo,dtsi_no")
            ramoops_compat = fdtget(dtb_path, "s", "/reserved-memory/ramoops@62000000", "compatible")
            dtb_info.update(
                {
                    "qcom_msm_id": msm_id,
                    "qcom_board_id": board_id,
                    "oppo_dtsi_no": dtsi_no,
                    "ramoops_compatible": ramoops_compat,
                }
            )
            if msm_id != "394 65536":
                errors.append(f"Expected qcom,msm-id='394 65536' (394 0x10000), got '{msm_id}'")
            if board_id != "34 0":
                errors.append(f"Expected qcom,board-id='34 0', got '{board_id}'")
            if dtsi_no != "19021":
                errors.append(f"Expected oppo,dtsi_no='19021', got '{dtsi_no}'")
            if ramoops_compat != "ramoops":
                errors.append(f"Expected ramoops compatible='ramoops', got '{ramoops_compat}'")

    manifest = {
        "stage": "Stage 1 - Mainline GKI 6.12 SM6125 Bring-up",
        "target": args.target,
        "uts_release": uts_release,
        "image_sha256": sha256_file(image_raw) if image_raw.is_file() else "",
        "image_gz_sha256": sha256_file(image_gz) if image_gz.is_file() else "",
        "config_sha256": sha256_file(cfg_path) if cfg_path.is_file() else "",
        "dtb": dtb_info,
        "gate_passed": len(errors) == 0,
        "errors": errors,
    }
    manifest_path = reports / f"stage1-612-{args.target}-manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(manifest, indent=2))
    if errors:
        for err in errors:
            print(f"[FAIL] {err}")
        raise SystemExit(1)

    print(f"[PASS] All Stage 1 GKI 6.12 gates passed for {args.target} ({uts_release})")


if __name__ == "__main__":
    main()
