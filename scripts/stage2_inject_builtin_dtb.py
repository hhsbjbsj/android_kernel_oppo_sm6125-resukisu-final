#!/usr/bin/env python3
"""Inject clean Stage 2 Built-in DTB override + safe warm-reboot watchdog into Linux 6.12.

Why this exists (zero-partition-touch design):
- OPPO SM6125 ABL requires stock-dtb-1.dtb (qcom,board-id=<0 0> + __symbols__) to apply
  the physical dtbo partition overlay; otherwise ABL refuses to boot and bounces to Fastboot.
- Rather than erasing/flashing the phone's dtbo partition, we append stock-dtb-1.dtb to
  Image.gz so ABL always passes control cleanly to Linux 6.12.121, and at the very entry
  of setup_machine_fdt() we preserve ABL's /chosen (bootargs, initrd) and /memory nodes
  while switching initial_boot_params to our built-in sm6125-oppo-pchm30.dtb.
- Also adds an opt-in cmdline warm-reboot timer (pchm30_stage2_watchdog.auto_reboot_sec=N)
  so early bring-up hangs trigger a clean software warm-reboot preserving ramoops@62000000
  instead of requiring a hard Power+VolUp cold-reset (which wipes DRAM/pstore).
"""

from __future__ import annotations

import argparse
import re
import shutil
from pathlib import Path


DTB_ASM = """\
/* SPDX-License-Identifier: GPL-2.0 */
\t.section .init.rodata, "a"
\t.balign 8
\t.global pchm30_builtin_dtb_start
pchm30_builtin_dtb_start:
\t.incbin "pchm30_builtin.dtb"
\t.global pchm30_builtin_dtb_end
pchm30_builtin_dtb_end:
"""

WATCHDOG_C = """\
// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>

static unsigned int auto_reboot_sec;
module_param(auto_reboot_sec, uint, 0644);
MODULE_PARM_DESC(auto_reboot_sec, "Auto panic-dump + warm-reboot after N seconds for Stage 2 pstore capture (0=off)");

static struct delayed_work pchm30_reboot_work;

static void pchm30_auto_reboot_fn(struct work_struct *work)
{
\tif (!auto_reboot_sec)
\t\treturn;
\tpanic("pchm30_stage2_watchdog: %u s elapsed -> dumping full dmesg-ramoops-0!",
\t      auto_reboot_sec);
}

static int pchm30_reboot_notify(struct notifier_block *nb, unsigned long action, void *data)
{
\tif (!auto_reboot_sec)
\t\treturn NOTIFY_DONE;
\tif (action == SYS_RESTART) {
\t\tauto_reboot_sec = 0;
\t\tpanic("pchm30_stage2_watchdog: intercepted userspace reboot (cmd=%s) -> dumping full dmesg-ramoops-0!",
\t\t      data ? (const char *)data : "NULL");
\t}
\treturn NOTIFY_DONE;
}

static struct notifier_block pchm30_reboot_nb = {
\t.notifier_call = pchm30_reboot_notify,
\t.priority = INT_MAX,
};

static int __init pchm30_stage2_watchdog_init(void)
{
\tif (!auto_reboot_sec)
\t\treturn 0;
\tpr_info("pchm30_stage2_watchdog: armed for %u seconds + reboot-capture (write 0 to disarm)\\n",
\t\tauto_reboot_sec);
\tregister_reboot_notifier(&pchm30_reboot_nb);
\tINIT_DELAYED_WORK(&pchm30_reboot_work, pchm30_auto_reboot_fn);
\tschedule_delayed_work(&pchm30_reboot_work, msecs_to_jiffies(auto_reboot_sec * 1000U));
\treturn 0;
}
late_initcall(pchm30_stage2_watchdog_init);
"""

HELPER_BLOCK = """\
#include <linux/libfdt.h>

extern const u8 pchm30_builtin_dtb_start[];
extern const u8 pchm30_builtin_dtb_end[];
/* Must NOT be __initdata: unflatten_device_tree() keeps pointers to property names/values inside this FDT! */
static u8 pchm30_fdt_buf[128 * 1024] __aligned(8);

static void __init pchm30_rename_fdt_node(void *fdt, const char *path, const char *new_name)
{
	int off = fdt_path_offset(fdt, path);

	if (off >= 0)
		fdt_set_name(fdt, off, new_name);
}

static void * __init pchm30_override_fdt(const void *abl_fdt)
{
\tint chosen_src, chosen_dst, node, mem_dst, len;
\tconst void *prop;
\tstatic const char * const chosen_props[] = {
\t\t"bootargs",
\t\t"linux,initrd-start",
\t\t"linux,initrd-end",
\t\t"kaslr-seed",
\t\t"rng-seed",
\t};
\tsize_t i;

\tif (fdt_check_header(pchm30_builtin_dtb_start) != 0)
\t\treturn NULL;
\tif (fdt_open_into(pchm30_builtin_dtb_start, pchm30_fdt_buf, sizeof(pchm30_fdt_buf)) != 0)
\t\treturn NULL;

\tif (abl_fdt && fdt_check_header(abl_fdt) == 0) {
\t\tchosen_src = fdt_path_offset(abl_fdt, "/chosen");
\t\tchosen_dst = fdt_path_offset(pchm30_fdt_buf, "/chosen");
\t\tif (chosen_dst < 0)
\t\t\tchosen_dst = fdt_add_subnode(pchm30_fdt_buf, 0, "chosen");

\t\tif (chosen_src >= 0 && chosen_dst >= 0) {
\t\t\tfor (i = 0; i < ARRAY_SIZE(chosen_props); i++) {
\t\t\t\tprop = fdt_getprop(abl_fdt, chosen_src, chosen_props[i], &len);
\t\t\t\tif (prop && len > 0)
\t\t\t\t\tfdt_setprop(pchm30_fdt_buf, chosen_dst, chosen_props[i], prop, len);
\t\t\t}
\t\t}

\t\t/* Preserve exact DRAM map populated by ABL (/memory*) */
\t\tfdt_for_each_subnode(node, abl_fdt, 0) {
\t\t\tconst char *dtype = fdt_getprop(abl_fdt, node, "device_type", &len);
\t\t\tconst char *nname;
\t\t\tif (!dtype || strcmp(dtype, "memory") != 0)
\t\t\t\tcontinue;
\t\t\tprop = fdt_getprop(abl_fdt, node, "reg", &len);
\t\t\tif (!prop || len <= 0)
\t\t\t\tcontinue;
\t\t\tnname = fdt_get_name(abl_fdt, node, NULL);
\t\t\tif (!nname)
\t\t\t\tcontinue;
\t\t\tmem_dst = fdt_subnode_offset(pchm30_fdt_buf, 0, nname);
\t\t\tif (mem_dst < 0)
\t\t\t\tmem_dst = fdt_add_subnode(pchm30_fdt_buf, 0, nname);
\t\t\tif (mem_dst >= 0) {
\t\t\t\tfdt_setprop_string(pchm30_fdt_buf, mem_dst, "device_type", "memory");
\t\t\t\tfdt_setprop(pchm30_fdt_buf, mem_dst, "reg", prop, len);
\t\t\t}
\t\t}
\t}

\t/* Align mainline SM6125 DT node names to OPPO/Android init.target.rc & fstab paths:
\t *   /soc@0                       -> /soc
\t *   /soc/ufs@4804000             -> /soc/ufshc@4804000 (/dev/block/platform/soc/4804000.ufshc)
\t *   /soc/mmc@4784000             -> /soc/sdhci@4784000 (/devices/platform/soc/4784000.sdhci)
\t *   /soc/usb@4ef8800/usb@4e00000 -> /soc/usb@4ef8800/dwc3@4e00000 (/sys/class/udc/4e00000.dwc3)
\t */
\tpchm30_rename_fdt_node(pchm30_fdt_buf, "/soc@0/usb@4ef8800/usb@4e00000", "dwc3@4e00000");
\tpchm30_rename_fdt_node(pchm30_fdt_buf, "/soc@0/ufs@4804000", "ufshc@4804000");
\tpchm30_rename_fdt_node(pchm30_fdt_buf, "/soc@0/mmc@4784000", "sdhci@4784000");
\tpchm30_rename_fdt_node(pchm30_fdt_buf, "/soc@0", "soc");
\t{
\t\tint aliases_off = fdt_path_offset(pchm30_fdt_buf, "/aliases");
\t\tif (aliases_off >= 0)
\t\t\tfdt_setprop_string(pchm30_fdt_buf, aliases_off, "serial1",
\t\t\t\t\t   "/soc/geniqup@4cc0000/serial@4c90000");
\t}

\tfdt_pack(pchm30_fdt_buf);
\treturn pchm30_fdt_buf;
}
"""


def inject(kernel_dir: Path, compiled_dtb: Path) -> None:
    if not compiled_dtb.is_file() or compiled_dtb.stat().st_size < 4096:
        raise SystemExit(f"[FATAL] Compiled PCHM30 DTB missing or too small: {compiled_dtb}")

    kdir = kernel_dir / "arch/arm64/kernel"
    shutil.copy2(compiled_dtb, kdir / "pchm30_builtin.dtb")
    (kdir / "pchm30_builtin_dtb.S").write_text(DTB_ASM, encoding="utf-8")
    (kdir / "pchm30_stage2_watchdog.c").write_text(WATCHDOG_C, encoding="utf-8")

    mk = kdir / "Makefile"
    mk_text = mk.read_text(encoding="utf-8")
    if "pchm30_builtin_dtb.o" not in mk_text:
        mk.write_text(
            mk_text.rstrip()
            + "\nAFLAGS_pchm30_builtin_dtb.o += -I$(srctree)/arch/arm64/kernel\n"
            + "obj-y += pchm30_builtin_dtb.o pchm30_stage2_watchdog.o\n",
            encoding="utf-8",
        )

    setup_c = kdir / "setup.c"
    text = setup_c.read_text(encoding="utf-8")
    if "pchm30_override_fdt" in text:
        print("[SKIP] pchm30_override_fdt already patched into arch/arm64/kernel/setup.c")
        return

    # 1. Insert helper block right before setup_machine_fdt()
    fn_pat = re.compile(r"(static\s+void\s+__init\s+setup_machine_fdt\s*\([^)]*\)\s*\{)")
    m_fn = fn_pat.search(text)
    if not m_fn:
        raise SystemExit("[FATAL] Could not locate setup_machine_fdt() in arch/arm64/kernel/setup.c")
    text = text[: m_fn.start()] + HELPER_BLOCK + "\n" + text[m_fn.start() :]

    # 2. Override dt_virt immediately after fixmap_remap_fdt(...) inside setup_machine_fdt()
    remap_pat = re.compile(r"(void\s+\*dt_virt\s*=\s*fixmap_remap_fdt\([^;]+\);)")
    m_remap = remap_pat.search(text, m_fn.start() + len(HELPER_BLOCK))
    if not m_remap:
        raise SystemExit("[FATAL] Could not locate fixmap_remap_fdt() inside setup_machine_fdt()")

    inject_stmt = (
        "\n\t{\n"
        "\t\tvoid *pchm30_dt = pchm30_override_fdt(dt_virt);\n"
        "\t\tif (pchm30_dt)\n"
        "\t\t\tdt_virt = pchm30_dt;\n"
        "\t}\n"
    )
    text = text[: m_remap.end()] + inject_stmt + text[m_remap.end() :]

    setup_c.write_text(text, encoding="utf-8")
    print(f"[PASS] Injected built-in PCHM30 DTB ({compiled_dtb.stat().st_size} B) + warm-reboot watchdog into arch/arm64/kernel/")

    # 3. Stabilize SM6125 SKhynix UFS 2.1 link on PCHM30: skip unstable clk_scaling/hibern8/clkgating/rpm_autosuspend
    ufs_qcom = kernel_dir / "drivers/ufs/host/ufs-qcom.c"
    if ufs_qcom.is_file():
        uq_text = ufs_qcom.read_text(encoding="utf-8")
        if "oppo,pchm30" not in uq_text:
            cap_pat = re.compile(r"(static\s+void\s+ufs_qcom_set_caps\s*\(\s*struct\s+ufs_hba\s+\*hba\s*\)\s*\{\s*\n)")
            m_cap = cap_pat.search(uq_text)
            if not m_cap:
                raise SystemExit("[FATAL] Could not locate ufs_qcom_set_caps() in drivers/ufs/host/ufs-qcom.c")
            patch = (
                '\tif (of_machine_is_compatible("oppo,pchm30")) {\n'
                '\t\tdev_info(hba->dev, "pchm30: keeping UFS link active (disabling broken SM6125 clk_scaling/hibern8/clkgate)\\n");\n'
                '\t\treturn;\n'
                '\t}\n'
            )
            uq_text = uq_text[: m_cap.end()] + patch + uq_text[m_cap.end() :]
            ufs_qcom.write_text(uq_text, encoding="utf-8")
            print("[PASS] Patched ufs_qcom_set_caps() in drivers/ufs/host/ufs-qcom.c for PCHM30 UFS stability")

    # 4. Stage native BOE NT36525B 3-lane DSI panel driver (compiled via CONFIG_DRM_MSM_DSI=y -> zero Kconfig/ccache churn!)
    repo_root = Path(__file__).resolve().parent.parent
    panel_src = repo_root / "kernel/drivers/panel-oppo-nt36525b-boe.c"
    if panel_src.is_file():
        panel_dir = kernel_dir / "drivers/gpu/drm/panel"
        shutil.copy2(panel_src, panel_dir / "panel-oppo-nt36525b-boe.c")
        pmk = panel_dir / "Makefile"
        pmk_text = pmk.read_text(encoding="utf-8")
        if "panel-oppo-nt36525b-boe.o" not in pmk_text:
            pmk.write_text(
                pmk_text.rstrip() + "\nobj-$(CONFIG_DRM_MSM_DSI) += panel-oppo-nt36525b-boe.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/gpu/drm/panel/panel-oppo-nt36525b-boe.c (built-in via CONFIG_DRM_MSM_DSI=y)")

    # 4b. Stage native Novatek NT36525B SPI NoFlash touch driver (compiled via CONFIG_TOUCHSCREEN_NOVATEK_NVT_TS=y -> zero Kconfig/ccache churn!)
    touch_src = repo_root / "kernel/drivers/touch-oppo-nt36525b-spi.c"
    if touch_src.is_file():
        touch_dir = kernel_dir / "drivers/input/touchscreen"
        shutil.copy2(touch_src, touch_dir / "touch-oppo-nt36525b-spi.c")
        tmk = touch_dir / "Makefile"
        tmk_text = tmk.read_text(encoding="utf-8")
        if "touch-oppo-nt36525b-spi.o" not in tmk_text:
            tmk.write_text(
                tmk_text.rstrip() + "\nobj-$(CONFIG_TOUCHSCREEN_NOVATEK_NVT_TS) += touch-oppo-nt36525b-spi.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/input/touchscreen/touch-oppo-nt36525b-spi.c (built-in via CONFIG_TOUCHSCREEN_NOVATEK_NVT_TS=y)")

    # 4c. Stage read-only PMI632 SMB5/QGauge battery & USB power_supply driver (built-in via CONFIG_POWER_SUPPLY=y -> zero Kconfig/ccache churn!)
    batt_src = repo_root / "kernel/drivers/power-oppo-pmi632-battery.c"
    if batt_src.is_file():
        batt_dir = kernel_dir / "drivers/power/supply"
        shutil.copy2(batt_src, batt_dir / "power-oppo-pmi632-battery.c")
        bmk = batt_dir / "Makefile"
        bmk_text = bmk.read_text(encoding="utf-8")
        if "power-oppo-pmi632-battery.o" not in bmk_text:
            bmk.write_text(
                bmk_text.rstrip() + "\nobj-$(CONFIG_POWER_SUPPLY) += power-oppo-pmi632-battery.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/power/supply/power-oppo-pmi632-battery.c (built-in via CONFIG_POWER_SUPPLY=y)")

    # 4d. Allow Android 17 wificond NL80211_CMD_TRIGGER_SCAN on WCN3990 ath10k_snoc:
    #     gracefully strip NL80211_SCAN_FLAG_RANDOM_ADDR when wiphy lacks random-MAC scan feature instead of -EOPNOTSUPP (95)!
    nl80211_c = kernel_dir / "net/wireless/nl80211.c"
    if nl80211_c.is_file():
        nl_text = nl80211_c.read_text(encoding="utf-8")
        if "pchm30_strip_rand_mac" not in nl_text:
            pat = re.compile(r"(\*flags\s*=\s*nla_get_u32\(attrs\[NL80211_ATTR_SCAN_FLAGS\]\);\s*\n)")
            m_nl = pat.search(nl_text)
            if not m_nl:
                raise SystemExit("[FATAL] Could not locate NL80211_ATTR_SCAN_FLAGS parse in net/wireless/nl80211.c")
            patch_nl = (
                "\t/* pchm30_strip_rand_mac: strip unsupported RANDOM_ADDR flag so Android wificond scans succeed on ath10k_snoc */\n"
                "\tif ((*flags & NL80211_SCAN_FLAG_RANDOM_ADDR) &&\n"
                "\t    !(wiphy->features & (is_sched_scan ? NL80211_FEATURE_SCHED_SCAN_RANDOM_MAC_ADDR : NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR)))\n"
                "\t\t*flags &= ~NL80211_SCAN_FLAG_RANDOM_ADDR;\n"
            )
            nl_text = nl_text[: m_nl.end()] + patch_nl + nl_text[m_nl.end() :]
            nl80211_c.write_text(nl_text, encoding="utf-8")
            print("[PASS] Patched net/wireless/nl80211.c to strip unsupported NL80211_SCAN_FLAG_RANDOM_ADDR gracefully")

    # 4e. WCN3990 WLAN.HL.3.0.2 vdev_start live quirk switcher + WMI diagnostics (zero header/Kconfig churn!)
    ath_core = kernel_dir / "drivers/net/wireless/ath/ath10k/core.c"
    if ath_core.is_file():
        ac_text = ath_core.read_text(encoding="utf-8")
        if "ath10k_pchm30_vdev_quirk" not in ac_text:
            target_c = "module_param(fw_diag_log, bool, 0644);\n"
            if target_c not in ac_text:
                raise SystemExit("[FATAL] Could not locate fw_diag_log module_param in ath10k/core.c")
            patch_c = (
                "unsigned int ath10k_pchm30_vdev_quirk = 1;\n"
                "EXPORT_SYMBOL(ath10k_pchm30_vdev_quirk);\n"
                "module_param_named(pchm30_vdev_quirk, ath10k_pchm30_vdev_quirk, uint, 0644);\n"
                + target_c
            )
            ac_text = ac_text.replace(target_c, patch_c, 1)
            ath_core.write_text(ac_text, encoding="utf-8")
            print("[PASS] Added pchm30_vdev_quirk module_param to drivers/net/wireless/ath/ath10k/core.c")

    ath_mac = kernel_dir / "drivers/net/wireless/ath/ath10k/mac.c"
    if ath_mac.is_file():
        am_text = ath_mac.read_text(encoding="utf-8")
        if "pchm30_vdev_diag" not in am_text:
            target_m = '\tath10k_dbg(ar, ATH10K_DBG_MAC,\n\t\t   "mac vdev %d start center_freq %d phymode %s\\n",\n'
            if target_m not in am_text:
                raise SystemExit("[FATAL] Could not locate mac vdev start dbg in ath10k/mac.c")
            diag_m = (
                '\t/* pchm30_vdev_diag */\n'
                '\t{\n'
                '\t\textern unsigned int ath10k_pchm30_vdev_quirk;\n'
                '\t\tif (ath10k_pchm30_vdev_quirk & 1) {\n'
                '\t\t\tif (!arg.bcn_intval) arg.bcn_intval = 100;\n'
                '\t\t\tif (!arg.dtim_period) arg.dtim_period = 1;\n'
                '\t\t}\n'
                '\t\tif (ath10k_pchm30_vdev_quirk & 2) {\n'
                '\t\t\targ.channel.allow_ht = true;\n'
                '\t\t\targ.channel.allow_vht = true;\n'
                '\t\t}\n'
                '\t\tif (ath10k_pchm30_vdev_quirk & 8) {\n'
                '\t\t\targ.channel.max_power = chandef->chan->max_power;\n'
                '\t\t\targ.channel.max_reg_power = chandef->chan->max_reg_power;\n'
                '\t\t}\n'
                '\t\tif (ath10k_pchm30_vdev_quirk & 16)\n'
                '\t\t\tath10k_wmi_dbglog_cfg(ar, 0xffffffffULL, 0);\n'
                '\t\tath10k_info(ar, "vdev_start q=0x%x id=%u type=%u restart=%d freq=%u cf1=%u cf2=%u mode=%u bcn=%u dtim=%u pwr=%u/%u ant=%u\\n",\n'
                '\t\t\t    ath10k_pchm30_vdev_quirk, arg.vdev_id, arvif->vdev_type, restart,\n'
                '\t\t\t    arg.channel.freq, arg.channel.band_center_freq1, arg.channel.band_center_freq2,\n'
                '\t\t\t    arg.channel.mode, arg.bcn_intval, arg.dtim_period,\n'
                '\t\t\t    arg.channel.max_power, arg.channel.max_reg_power, arg.channel.max_antenna_gain);\n'
                '\t}\n'
            )
            am_text = am_text.replace(target_m, diag_m + target_m, 1)
            ath_mac.write_text(am_text, encoding="utf-8")
            print("[PASS] Added pchm30_vdev_quirk + vdev_start diagnostic to drivers/net/wireless/ath/ath10k/mac.c")

    ath_wmi_tlv = kernel_dir / "drivers/net/wireless/ath/ath10k/wmi-tlv.c"
    if ath_wmi_tlv.is_file():
        wt_text = ath_wmi_tlv.read_text(encoding="utf-8")
        if "pchm30_vdev_ext_tlv" not in wt_text:
            target_wt0 = (
                "static struct sk_buff *\n"
                "ath10k_wmi_tlv_op_gen_vdev_start(struct ath10k *ar,\n"
                "\t\t\t\t const struct wmi_vdev_start_request_arg *arg,\n"
                "\t\t\t\t bool restart)\n"
                "{\n"
                "\tstruct wmi_tlv_vdev_start_cmd *cmd;\n"
            )
            target_wt1 = (
                "\tlen = (sizeof(*tlv) + sizeof(*cmd)) +\n"
                "\t      (sizeof(*tlv) + sizeof(*ch)) +\n"
                "\t      (sizeof(*tlv) + 0);\n"
            )
            target_wt2 = (
                "\ttlv->tag = __cpu_to_le16(WMI_TLV_TAG_STRUCT_VDEV_START_REQUEST_CMD);\n"
                "\ttlv->len = __cpu_to_le16(sizeof(*cmd));\n"
            )
            target_wt3 = "\tptr += sizeof(*tlv);\n\tptr += sizeof(*cmd);\n"
            pos0 = wt_text.find(target_wt0)
            if pos0 >= 0:
                head = wt_text[:pos0]
                tail = wt_text[pos0:]
                if target_wt1 in tail and target_wt2 in tail and target_wt3 in tail:
                    rep_wt0 = (
                        "extern unsigned int ath10k_pchm30_vdev_quirk;\n"
                        + target_wt0
                        + "\tsize_t ext_cmd_pad = (ath10k_pchm30_vdev_quirk & 4) ? 20 : 0;\n"
                    )
                    rep_wt1 = (
                        "\t/* pchm30_vdev_ext_tlv */\n"
                        "\tlen = (sizeof(*tlv) + sizeof(*cmd) + ext_cmd_pad) +\n"
                        "\t      (sizeof(*tlv) + sizeof(*ch)) +\n"
                        "\t      (sizeof(*tlv) + 0);\n"
                    )
                    rep_wt2 = (
                        "\ttlv->tag = __cpu_to_le16(WMI_TLV_TAG_STRUCT_VDEV_START_REQUEST_CMD);\n"
                        "\ttlv->len = __cpu_to_le16(sizeof(*cmd) + ext_cmd_pad);\n"
                    )
                    rep_wt3 = (
                        "\tif (ext_cmd_pad >= 8) {\n"
                        "\t\t__le32 *ext = (__le32 *)((u8 *)cmd + sizeof(*cmd));\n"
                        "\t\text[0] = __cpu_to_le32(1);\n"
                        "\t\text[1] = __cpu_to_le32(1);\n"
                        "\t}\n"
                        "\tptr += sizeof(*tlv);\n\tptr += sizeof(*cmd) + ext_cmd_pad;\n"
                    )
                    tail = tail.replace(target_wt0, rep_wt0, 1)
                    tail = tail.replace(target_wt1, rep_wt1, 1)
                    tail = tail.replace(target_wt2, rep_wt2, 1)
                    tail = tail.replace(target_wt3, rep_wt3, 1)
                    ath_wmi_tlv.write_text(head + tail, encoding="utf-8")
                    print("[PASS] Added optional WLAN.HL.3.x extended vdev_start TLV to drivers/net/wireless/ath/ath10k/wmi-tlv.c")

    ath_wmi = kernel_dir / "drivers/net/wireless/ath/ath10k/wmi.c"
    if ath_wmi.is_file():
        aw_text = ath_wmi.read_text(encoding="utf-8")
        if "pchm30_vdev_resp_diag" not in aw_text:
            target_w = '\tstatus = __le32_to_cpu(arg.status);\n\tif (WARN_ON_ONCE(status)) {\n'
            if target_w in aw_text:
                diag_w = (
                    '\t/* pchm30_vdev_resp_diag */\n'
                    '\tstatus = __le32_to_cpu(arg.status);\n'
                    '\tif (status)\n'
                    '\t\tath10k_info(ar, "vdev_start_resp id=%u req=%u resp_type=%u status=0x%x\\n",\n'
                    '\t\t\t    __le32_to_cpu(arg.vdev_id), __le32_to_cpu(arg.req_id),\n'
                    '\t\t\t    __le32_to_cpu(arg.resp_type), status);\n'
                    '\tif (WARN_ON_ONCE(status)) {\n'
                )
                aw_text = aw_text.replace(target_w, diag_w, 1)
            target_dbg = '\ttrace_ath10k_wmi_dbglog(ar, skb->data, skb->len);\n'
            if target_dbg in aw_text:
                diag_dbg = (
                    '\t{\n'
                    '\t\textern unsigned int ath10k_pchm30_vdev_quirk;\n'
                    '\t\tif (ath10k_pchm30_vdev_quirk & 16)\n'
                    '\t\t\tath10k_info(ar, "fw_dbglog len=%u %*ph\\n", skb->len, min_t(int, skb->len, 48), skb->data);\n'
                    '\t}\n'
                )
                aw_text = aw_text.replace(target_dbg, diag_dbg + target_dbg, 1)
            ath_wmi.write_text(aw_text, encoding="utf-8")
            print("[PASS] Added vdev_start_resp + fw_dbglog diagnostic print to drivers/net/wireless/ath/ath10k/wmi.c")

    # 5. Guard SM6125 OSM LUT row 0 (300MHz GPLL0/2) against 0 kHz -> unblocks Gold cluster CPU4..7 policy4!
    cpufreq_c = kernel_dir / "drivers/cpufreq/qcom-cpufreq-hw.c"
    if cpufreq_c.is_file():
        cf_text = cpufreq_c.read_text(encoding="utf-8")
        if "oppo,pchm30" not in cf_text:
            target = "\t\tif (src)\n\t\t\tfreq = xo_rate * lval / 1000;\n\t\telse\n\t\t\tfreq = cpu_hw_rate / 1000;\n"
            if target not in cf_text:
                raise SystemExit("[FATAL] Could not locate freq calculation in drivers/cpufreq/qcom-cpufreq-hw.c")
            replacement = (
                target
                + '\t\tif (!freq && of_machine_is_compatible("oppo,pchm30"))\n'
                + "\t\t\tfreq = cpu_hw_rate ? (cpu_hw_rate / 1000) : 300000;\n"
            )
            cf_text = cf_text.replace(target, replacement, 1)
            cpufreq_c.write_text(cf_text, encoding="utf-8")
            print("[PASS] Patched qcom-cpufreq-hw.c LUT row-0 300MHz guard for PCHM30 Gold cluster CPU4..7")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel-dir", type=Path, required=True)
    ap.add_argument("--dtb", type=Path, required=True)
    args = ap.parse_args()
    inject(args.kernel_dir, args.dtb)


if __name__ == "__main__":
    main()
