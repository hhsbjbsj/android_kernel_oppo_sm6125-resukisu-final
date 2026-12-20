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
arch_initcall(pchm30_stage2_watchdog_init);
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
    #    (v46 test confirmed UFSHCD_CAP_HIBERN8_WITH_CLK_GATING trips saved_uic_err=64 on SKhynix M-PHY -> keep disabled!)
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

    # 4c2. Stage PMI632 VIB_LDO /sys/class/leds/vibrator driver (built-in via CONFIG_LEDS_CLASS=y)
    vib_src = repo_root / "kernel/drivers/vibrator-oppo-pmi632-ldo.c"
    if vib_src.is_file():
        leds_dir = kernel_dir / "drivers/leds"
        shutil.copy2(vib_src, leds_dir / "vibrator-oppo-pmi632-ldo.c")
        lmk = leds_dir / "Makefile"
        lmk_text = lmk.read_text(encoding="utf-8")
        if "vibrator-oppo-pmi632-ldo.o" not in lmk_text:
            lmk.write_text(
                lmk_text.rstrip() + "\nobj-$(CONFIG_LEDS_CLASS) += vibrator-oppo-pmi632-ldo.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/leds/vibrator-oppo-pmi632-ldo.c (built-in via CONFIG_LEDS_CLASS=y)")

    # 4c3. Stage Awinic AW87339 stereo PA ASoC aux-codec driver (built-in via CONFIG_SND_SOC_WCD937X_SDW=y)
    aw_src = repo_root / "kernel/drivers/aw87339-oppo-pa.c"
    if aw_src.is_file():
        codecs_dir = kernel_dir / "sound/soc/codecs"
        shutil.copy2(aw_src, codecs_dir / "aw87339-oppo-pa.c")
        cmk = codecs_dir / "Makefile"
        cmk_text = cmk.read_text(encoding="utf-8")
        if "aw87339-oppo-pa.o" not in cmk_text:
            cmk.write_text(
                cmk_text.rstrip() + "\nobj-$(CONFIG_SND_SOC_WCD937X_SDW) += aw87339-oppo-pa.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged sound/soc/codecs/aw87339-oppo-pa.c (built-in via CONFIG_SND_SOC_WCD937X_SDW=y)")

    # 4c3b. Stage shmem-backed /dev/ashmem compat misc driver (fixes WebView 200% CPU EPERM/ENOENT spin)
    ash_src = repo_root / "kernel/drivers/ashmem-pchm30-compat.c"
    if ash_src.is_file():
        misc_dir = kernel_dir / "drivers/misc"
        shutil.copy2(ash_src, misc_dir / "ashmem-pchm30-compat.c")
        mmk = misc_dir / "Makefile"
        mmk_text = mmk.read_text(encoding="utf-8")
        if "ashmem-pchm30-compat.o" not in mmk_text:
            mmk.write_text(
                mmk_text.rstrip() + "\nobj-y += ashmem-pchm30-compat.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/misc/ashmem-pchm30-compat.c (built-in /dev/ashmem compat)")

    # 4c4. Allow PM8008 camera PMIC to probe regulators cleanly when no TLMM IRQ is wired (client->irq <= 0)
    pm8008_c = kernel_dir / "drivers/mfd/qcom-pm8008.c"
    if pm8008_c.is_file():
        pm_text = pm8008_c.read_text(encoding="utf-8")
        if "pchm30_no_irq" not in pm_text:
            target_pm = "\tusleep_range(1000, 2000);\n\n\tname = devm_kasprintf(dev, GFP_KERNEL"
            if target_pm not in pm_text:
                raise SystemExit("[FATAL] Could not locate post-reset block in drivers/mfd/qcom-pm8008.c")
            rep_pm = (
                "\tusleep_range(1000, 2000);\n\n"
                "\t/* pchm30_no_irq: OPPO PCHM30 wires no TLMM IRQ to PM8008; register LDO regulators directly */\n"
                "\tif (client->irq <= 0)\n"
                "\t\treturn devm_mfd_add_devices(dev, PLATFORM_DEVID_AUTO,\n"
                "\t\t\t\t\t    pm8008_cells, 1, NULL, 0, NULL);\n\n"
                "\tname = devm_kasprintf(dev, GFP_KERNEL"
            )
            pm_text = pm_text.replace(target_pm, rep_pm, 1)
            pm8008_c.write_text(pm_text, encoding="utf-8")
            print("[PASS] Patched drivers/mfd/qcom-pm8008.c for IRQ-less regulator bring-up on PCHM30")

    # 4c5. Log exact clock ID/freq/attr/root on q6afe_set_lpass_clock failure for zero-guesswork audio diagnostics
    q6afe_c = kernel_dir / "sound/soc/qcom/qdsp6/q6afe.c"
    if q6afe_c.is_file():
        q6_text = q6afe_c.read_text(encoding="utf-8")
        if "pchm30_q6afe_clk_log" not in q6_text:
            target_q6 = (
                "\treturn q6afe_set_param(afe, NULL, &cset, AFE_PARAM_ID_CLOCK_SET,\n"
                "\t\t\t       AFE_MODULE_CLOCK_SET, sizeof(cset),\n"
                "\t\t\t       AFE_CLK_TOKEN);"
            )
            if target_q6 in q6_text:
                rep_q6 = (
                    "\t/* pchm30_q6afe_clk_log */\n"
                    "\t{\n"
                    "\t\tint ret = q6afe_set_param(afe, NULL, &cset, AFE_PARAM_ID_CLOCK_SET,\n"
                    "\t\t\t\t\t  AFE_MODULE_CLOCK_SET, sizeof(cset),\n"
                    "\t\t\t\t\t  AFE_CLK_TOKEN);\n"
                    "\t\tif (ret)\n"
                    '\t\t\tdev_err(dev, "set_lpass_clock id=0x%x freq=%u attr=%d root=%d ret=%d\\n",\n'
                    "\t\t\t\tclk_id, freq, attri, clk_root, ret);\n"
                    "\t\treturn ret;\n"
                    "\t}"
                )
                q6_text = q6_text.replace(target_q6, rep_q6, 1)
                q6afe_c.write_text(q6_text, encoding="utf-8")
                print("[PASS] Patched sound/soc/qcom/qdsp6/q6afe.c with clock failure diagnostic log")

    # 4c6. Fix upstream Linux 6.12 CAMSS_660 ISPIF allocation omission + mutable sensor->CSIPHY links for dual sensors (hi846 + s5k3p9sp)
    camss_c = kernel_dir / "drivers/media/platform/qcom/camss/camss.c"
    if camss_c.is_file():
        cm_text = camss_c.read_text(encoding="utf-8")
        cm_changed = False
        old_ispif = "\tif (camss->res->version == CAMSS_8x16 ||\n\t    camss->res->version == CAMSS_8x96) {"
        if old_ispif in cm_text:
            cm_text = cm_text.replace(old_ispif, "\tif (camss->res->ispif_res) {", 1)
            cm_changed = True
        old_slink_612 = (
            "\t\t\tret = media_create_pad_link(sensor, i,\n"
            "\t\t\t\tinput, MSM_CSIPHY_PAD_SINK,\n"
            "\t\t\t\tMEDIA_LNK_FL_IMMUTABLE | MEDIA_LNK_FL_ENABLED);"
        )
        old_slink_618 = (
            "\t\tret = media_create_pad_link(sensor, i, input,\n"
            "\t\t\t\t\t    MSM_CSIPHY_PAD_SINK,\n"
            "\t\t\t\t\t    MEDIA_LNK_FL_IMMUTABLE | MEDIA_LNK_FL_ENABLED);"
        )
        new_slink = (
            "\t\t/* pchm30_mutable_sensor_link: allow rear hi846 and front s5k3p9sp to share CSIPHY0 via MIPI mux */\n"
            "\t\tret = media_create_pad_link(sensor, i, input,\n"
            "\t\t\t\t\t    MSM_CSIPHY_PAD_SINK,\n"
            "\t\t\t\t\t    0);"
        )
        if old_slink_612 in cm_text:
            cm_text = cm_text.replace(old_slink_612, new_slink, 1)
            cm_changed = True
        elif old_slink_618 in cm_text:
            cm_text = cm_text.replace(old_slink_618, new_slink, 1)
            cm_changed = True
        elif "pchm30_mutable_sensor_link" not in cm_text:
            raise SystemExit("[FATAL] Could not locate sensor->csiphy media_create_pad_link in camss.c")
        if cm_changed:
            camss_c.write_text(cm_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/platform/qcom/camss/camss.c (ISPIF alloc for CAMSS_660 + mutable dual-sensor CSIPHY links)")

    # 4c6b. Stage native Samsung S5K3P9SP 16MP Front Camera driver (compiled via CONFIG_VIDEO_HI846=y -> zero Kconfig churn!)
    s5k_src = repo_root / "kernel/drivers/pchm30_s5k3p9sp.c"
    if s5k_src.is_file():
        i2c_cam_dir = kernel_dir / "drivers/media/i2c"
        shutil.copy2(s5k_src, i2c_cam_dir / "pchm30_s5k3p9sp.c")
        imk = i2c_cam_dir / "Makefile"
        imk_text = imk.read_text(encoding="utf-8")
        if "pchm30_s5k3p9sp.o" not in imk_text:
            imk.write_text(
                imk_text.rstrip() + "\nobj-$(CONFIG_VIDEO_HI846) += pchm30_s5k3p9sp.o\n",
                encoding="utf-8",
            )
        print("[PASS] Staged drivers/media/i2c/pchm30_s5k3p9sp.c (built-in via CONFIG_VIDEO_HI846=y)")

    # 4c7. Fix upstream hi846.c power-on reset pulse/5ms timing, MIPI mux GPIO27 LOW, & 4-lane default mode bug (640x480 has 0 4-lane regs!)
    hi846_c = kernel_dir / "drivers/media/i2c/hi846.c"
    if hi846_c.is_file():
        h_text = hi846_c.read_text(encoding="utf-8")
        if "pchm30_hi846_fix" not in h_text:
            old_struct = "\tstruct gpio_desc *rst_gpio;\n\tstruct gpio_desc *shutdown_gpio;\n"
            new_struct = "\tstruct gpio_desc *rst_gpio;\n\tstruct gpio_desc *shutdown_gpio;\n\tstruct gpio_desc *mipisel_gpio;\n"
            if old_struct not in h_text:
                raise SystemExit("[FATAL] Could not locate gpio_desc fields in drivers/media/i2c/hi846.c")
            h_text = h_text.replace(old_struct, new_struct, 1)

            old_rst = '\thi846->rst_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);'
            new_rst = (
                '\t/* pchm30_hi846_fix: start with RESET asserted (physical LOW) + shared MIPI mux GPIO27 */\n'
                '\thi846->rst_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);\n'
                '\thi846->mipisel_gpio = devm_gpiod_get_optional(dev, "mipisel", GPIOD_OUT_LOW | GPIOD_FLAGS_BIT_NONEXCLUSIVE);\n'
                '\tif (IS_ERR(hi846->mipisel_gpio))\n'
                '\t\treturn PTR_ERR(hi846->mipisel_gpio);'
            )
            if old_rst not in h_text:
                raise SystemExit("[FATAL] Could not locate rst_gpio init in drivers/media/i2c/hi846.c")
            h_text = h_text.replace(old_rst, new_rst, 1)

            old_pon = (
                "static int hi846_power_on(struct hi846 *hi846)\n"
                "{\n"
                "\tint ret;\n\n"
                "\tret = regulator_bulk_enable(HI846_NUM_SUPPLIES, hi846->supplies);\n"
                "\tif (ret < 0)\n"
                "\t\treturn ret;\n\n"
                "\tret = clk_prepare_enable(hi846->clock);\n"
                "\tif (ret < 0)\n"
                "\t\tgoto err_reg;\n\n"
                "\tif (hi846->shutdown_gpio)\n"
                "\t\tgpiod_set_value_cansleep(hi846->shutdown_gpio, 0);\n\n"
                "\t/* 30us = 2400 cycles at 80Mhz */\n"
                "\tusleep_range(30, 60);\n"
                "\tif (hi846->rst_gpio)\n"
                "\t\tgpiod_set_value_cansleep(hi846->rst_gpio, 0);\n"
                "\tusleep_range(30, 60);\n\n"
                "\treturn 0;\n"
            )
            new_pon = (
                "static int hi846_power_on(struct hi846 *hi846)\n"
                "{\n"
                "\tint ret;\n\n"
                "\tif (hi846->mipisel_gpio)\n"
                "\t\tgpiod_set_value_cansleep(hi846->mipisel_gpio, 0);\n\n"
                "\tif (hi846->rst_gpio) {\n"
                "\t\tgpiod_set_value_cansleep(hi846->rst_gpio, 1);\n"
                "\t\tusleep_range(1000, 2000);\n"
                "\t}\n\n"
                "\tret = regulator_bulk_enable(HI846_NUM_SUPPLIES, hi846->supplies);\n"
                "\tif (ret < 0)\n"
                "\t\treturn ret;\n\n"
                "\tret = clk_prepare_enable(hi846->clock);\n"
                "\tif (ret < 0)\n"
                "\t\tgoto err_reg;\n\n"
                "\tif (hi846->shutdown_gpio)\n"
                "\t\tgpiod_set_value_cansleep(hi846->shutdown_gpio, 0);\n\n"
                "\tusleep_range(1000, 2000);\n"
                "\tif (hi846->rst_gpio)\n"
                "\t\tgpiod_set_value_cansleep(hi846->rst_gpio, 0);\n"
                "\tusleep_range(5000, 6000);\n\n"
                "\treturn 0;\n"
            )
            if old_pon not in h_text:
                raise SystemExit("[FATAL] Could not locate hi846_power_on() in drivers/media/i2c/hi846.c")
            h_text = h_text.replace(old_pon, new_pon, 1)

            old_mode = "\thi846->cur_mode = &supported_modes[0];"
            new_mode = "\thi846->cur_mode = (hi846->nr_lanes == 4) ? &supported_modes[2] : &supported_modes[0];"
            if old_mode not in h_text:
                raise SystemExit("[FATAL] Could not locate cur_mode init in drivers/media/i2c/hi846.c")
            h_text = h_text.replace(old_mode, new_mode, 1)

            old_ctrl = (
                "\tret = pm_runtime_get_if_in_use(&client->dev);\n"
                "\tif (!ret || ret == -EAGAIN)\n"
                "\t\treturn 0;\n"
            )
            new_ctrl = (
                "\tret = pm_runtime_get_if_in_use(&client->dev);\n"
                "\tif (!ret || ret == -EAGAIN)\n"
                "\t\treturn 0;\n"
                "\tret = 0;\n"
            )
            if old_ctrl not in h_text:
                raise SystemExit("[FATAL] Could not locate pm_runtime_get_if_in_use in drivers/media/i2c/hi846.c")
            h_text = h_text.replace(old_ctrl, new_ctrl, 1)

            hi846_c.write_text(h_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/i2c/hi846.c (mipisel LOW + reset pulse + 5ms delay + 4-lane default + set_ctrl ret=0)")

    # 4c8b. Prevent SM6125 CAMSS hard reboot on close(/dev/video0) when media links are active:
    #       keep CSIPHY/CSID/ISPIF clocks & runtime PM warm once enabled, while still running IRQ mask/unmask,
    #       clock-rate updates, hardware resets, and sensor pm_runtime power-off cleanly between rear/front switches.
    ispif_c = kernel_dir / "drivers/media/platform/qcom/camss/camss-ispif.c"
    if ispif_c.is_file():
        ip_text = ispif_c.read_text(encoding="utf-8")
        if "pchm30_ispif_clk_keep" not in ip_text:
            old_ip = (
                "\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto exit;\n\n"
                "\t\tret = camss_enable_clocks(ispif->nclocks, ispif->clock, dev);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\tgoto exit;\n"
                "\t\t}\n\n"
                "\t\tret = ispif_reset(ispif, line->vfe_id);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\tcamss_disable_clocks(ispif->nclocks, ispif->clock);\n"
                "\t\t\tgoto exit;\n"
                "\t\t}\n\n"
                "\t\tispif->intf_cmd[line->vfe_id].cmd_0 = CMD_ALL_NO_CHANGE;\n"
                "\t\tispif->intf_cmd[line->vfe_id].cmd_1 = CMD_ALL_NO_CHANGE;\n\n"
                "\t\tispif->power_count++;\n"
                "\t} else {\n"
                "\t\tif (ispif->power_count == 0) {\n"
                "\t\t\tdev_err(dev, \"ispif power off on power_count == 0\\n\");\n"
                "\t\t\tgoto exit;\n"
                "\t\t} else if (ispif->power_count == 1) {\n"
                "\t\t\tcamss_disable_clocks(ispif->nclocks, ispif->clock);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t}\n\n"
                "\t\tispif->power_count--;\n"
            )
            new_ip = (
                "\t\t/* pchm30_ispif_clk_keep: keep ISPIF clocks warm on SM6125 so close(vfd) never resets SoC */\n"
                "\t\t{\n"
                "\t\t\tstatic bool pchm30_ispif_clk_on;\n"
                "\t\t\tif (!pchm30_ispif_clk_on) {\n"
                "\t\t\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\t\t\tif (ret < 0)\n"
                "\t\t\t\t\tgoto exit;\n"
                "\t\t\t\tret = camss_enable_clocks(ispif->nclocks, ispif->clock, dev);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\tgoto exit;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tpchm30_ispif_clk_on = true;\n"
                "\t\t\t}\n"
                "\t\t}\n\n"
                "\t\tret = ispif_reset(ispif, line->vfe_id);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto exit;\n\n"
                "\t\tispif->intf_cmd[line->vfe_id].cmd_0 = CMD_ALL_NO_CHANGE;\n"
                "\t\tispif->intf_cmd[line->vfe_id].cmd_1 = CMD_ALL_NO_CHANGE;\n\n"
                "\t\tispif->power_count++;\n"
                "\t} else {\n"
                "\t\tif (ispif->power_count == 0) {\n"
                "\t\t\tdev_err(dev, \"ispif power off on power_count == 0\\n\");\n"
                "\t\t\tgoto exit;\n"
                "\t\t}\n\n"
                "\t\tispif->power_count--;\n"
            )
            if old_ip not in ip_text:
                raise SystemExit("[FATAL] Could not locate ispif_set_power block in camss-ispif.c")
            ip_text = ip_text.replace(old_ip, new_ip, 1)
            ispif_c.write_text(ip_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/platform/qcom/camss/camss-ispif.c (keep clocks warm across close(vfd))")

    csid_c = kernel_dir / "drivers/media/platform/qcom/camss/camss-csid.c"
    if csid_c.is_file():
        cd_text = csid_c.read_text(encoding="utf-8")
        if "pchm30_csid_clk_keep" not in cd_text:
            old_cd = (
                "\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\treturn ret;\n\n"
                "\t\tret = regulator_bulk_enable(csid->num_supplies,\n"
                "\t\t\t\t\t    csid->supplies);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tret = csid_set_clock_rates(csid);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tregulator_bulk_disable(csid->num_supplies,\n"
                "\t\t\t\t\t       csid->supplies);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tret = camss_enable_clocks(csid->nclocks, csid->clock, dev);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tregulator_bulk_disable(csid->num_supplies,\n"
                "\t\t\t\t\t       csid->supplies);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tcsid->phy.need_vc_update = true;\n\n"
                "\t\tenable_irq(csid->irq);\n\n"
                "\t\tret = csid->res->hw_ops->reset(csid);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tdisable_irq(csid->irq);\n"
                "\t\t\tcamss_disable_clocks(csid->nclocks, csid->clock);\n"
                "\t\t\tregulator_bulk_disable(csid->num_supplies,\n"
                "\t\t\t\t\t       csid->supplies);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tcsid->res->hw_ops->hw_version(csid);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csid->irq);\n"
                "\t\tcamss_disable_clocks(csid->nclocks, csid->clock);\n"
                "\t\tregulator_bulk_disable(csid->num_supplies,\n"
                "\t\t\t\t       csid->supplies);\n"
                "\t\tpm_runtime_put_sync(dev);\n"
                "\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t}\n"
            )
            new_cd = (
                "\t\t/* pchm30_csid_clk_keep: keep CSID clocks & supplies warm on SM6125 so close(vfd) never resets SoC */\n"
                "\t\t{\n"
                "\t\t\tstatic unsigned long pchm30_csid_on;\n"
                "\t\t\tif (!(pchm30_csid_on & BIT(csid->id))) {\n"
                "\t\t\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = regulator_bulk_enable(csid->num_supplies, csid->supplies);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = csid_set_clock_rates(csid);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tregulator_bulk_disable(csid->num_supplies, csid->supplies);\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = camss_enable_clocks(csid->nclocks, csid->clock, dev);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tregulator_bulk_disable(csid->num_supplies, csid->supplies);\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tpchm30_csid_on |= BIT(csid->id);\n"
                "\t\t\t} else {\n"
                "\t\t\t\tcsid_set_clock_rates(csid);\n"
                "\t\t\t}\n"
                "\t\t}\n\n"
                "\t\tcsid->phy.need_vc_update = true;\n\n"
                "\t\tenable_irq(csid->irq);\n\n"
                "\t\tret = csid->res->hw_ops->reset(csid);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tdisable_irq(csid->irq);\n"
                "\t\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tcsid->res->hw_ops->hw_version(csid);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csid->irq);\n"
                "\t\tcsid->res->parent_dev_ops->put(camss, csid->id);\n"
                "\t}\n"
            )
            if old_cd not in cd_text:
                raise SystemExit("[FATAL] Could not locate csid_set_power block in camss-csid.c")
            cd_text = cd_text.replace(old_cd, new_cd, 1)
            csid_c.write_text(cd_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/platform/qcom/camss/camss-csid.c (keep clocks warm across close(vfd))")

    csiphy_c = kernel_dir / "drivers/media/platform/qcom/camss/camss-csiphy.c"
    if csiphy_c.is_file():
        cp_text = csiphy_c.read_text(encoding="utf-8")
        if "pchm30_csiphy_clk_keep" not in cp_text:
            old_cp = (
                "\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\treturn ret;\n\n"
                "\t\tret = csiphy_set_clock_rates(csiphy);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tret = camss_enable_clocks(csiphy->nclocks, csiphy->clock, dev);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tenable_irq(csiphy->irq);\n\n"
                "\t\tcsiphy->res->hw_ops->reset(csiphy);\n\n"
                "\t\tcsiphy->res->hw_ops->hw_version_read(csiphy, dev);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csiphy->irq);\n\n"
                "\t\tcamss_disable_clocks(csiphy->nclocks, csiphy->clock);\n\n"
                "\t\tpm_runtime_put_sync(dev);\n"
                "\t}\n"
            )
            new_cp = (
                "\t\t/* pchm30_csiphy_clk_keep: keep CSIPHY clocks warm on SM6125 so close(vfd) never resets SoC */\n"
                "\t\t{\n"
                "\t\t\tstatic unsigned long pchm30_csiphy_on;\n"
                "\t\t\tif (!(pchm30_csiphy_on & BIT(csiphy->id))) {\n"
                "\t\t\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\t\t\tif (ret < 0)\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\tret = csiphy_set_clock_rates(csiphy);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = camss_enable_clocks(csiphy->nclocks, csiphy->clock, dev);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tpchm30_csiphy_on |= BIT(csiphy->id);\n"
                "\t\t\t} else {\n"
                "\t\t\t\tcsiphy_set_clock_rates(csiphy);\n"
                "\t\t\t}\n"
                "\t\t}\n\n"
                "\t\tenable_irq(csiphy->irq);\n\n"
                "\t\tcsiphy->res->hw_ops->reset(csiphy);\n\n"
                "\t\tcsiphy->res->hw_ops->hw_version_read(csiphy, dev);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csiphy->irq);\n"
                "\t}\n"
            )
            old_cp_618 = (
                "\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\treturn ret;\n\n"
                "\t\tret = regulator_bulk_enable(csiphy->num_supplies,\n"
                "\t\t\t\t\t    csiphy->supplies);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tret = csiphy_set_clock_rates(csiphy);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tregulator_bulk_disable(csiphy->num_supplies,\n"
                "\t\t\t\t\t       csiphy->supplies);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tret = camss_enable_clocks(csiphy->nclocks, csiphy->clock, dev);\n"
                "\t\tif (ret < 0) {\n"
                "\t\t\tregulator_bulk_disable(csiphy->num_supplies,\n"
                "\t\t\t\t\t       csiphy->supplies);\n"
                "\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\treturn ret;\n"
                "\t\t}\n\n"
                "\t\tenable_irq(csiphy->irq);\n\n"
                "\t\tcsiphy->res->hw_ops->reset(csiphy);\n\n"
                "\t\tcsiphy->res->hw_ops->hw_version_read(csiphy, dev);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csiphy->irq);\n\n"
                "\t\tcamss_disable_clocks(csiphy->nclocks, csiphy->clock);\n\n"
                "\t\tregulator_bulk_disable(csiphy->num_supplies, csiphy->supplies);\n\n"
                "\t\tpm_runtime_put_sync(dev);\n"
                "\t}\n"
            )
            new_cp_618 = (
                "\t\t/* pchm30_csiphy_clk_keep: keep CSIPHY clocks & supplies warm on SM6125 so close(vfd) never resets SoC */\n"
                "\t\t{\n"
                "\t\t\tstatic unsigned long pchm30_csiphy_on;\n"
                "\t\t\tif (!(pchm30_csiphy_on & BIT(csiphy->id))) {\n"
                "\t\t\t\tret = pm_runtime_resume_and_get(dev);\n"
                "\t\t\t\tif (ret < 0)\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\tret = regulator_bulk_enable(csiphy->num_supplies, csiphy->supplies);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = csiphy_set_clock_rates(csiphy);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tregulator_bulk_disable(csiphy->num_supplies, csiphy->supplies);\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tret = camss_enable_clocks(csiphy->nclocks, csiphy->clock, dev);\n"
                "\t\t\t\tif (ret < 0) {\n"
                "\t\t\t\t\tregulator_bulk_disable(csiphy->num_supplies, csiphy->supplies);\n"
                "\t\t\t\t\tpm_runtime_put_sync(dev);\n"
                "\t\t\t\t\treturn ret;\n"
                "\t\t\t\t}\n"
                "\t\t\t\tpchm30_csiphy_on |= BIT(csiphy->id);\n"
                "\t\t\t} else {\n"
                "\t\t\t\tcsiphy_set_clock_rates(csiphy);\n"
                "\t\t\t}\n"
                "\t\t}\n\n"
                "\t\tenable_irq(csiphy->irq);\n\n"
                "\t\tcsiphy->res->hw_ops->reset(csiphy);\n\n"
                "\t\tcsiphy->res->hw_ops->hw_version_read(csiphy, dev);\n"
                "\t} else {\n"
                "\t\tdisable_irq(csiphy->irq);\n"
                "\t}\n"
            )
            if old_cp in cp_text:
                cp_text = cp_text.replace(old_cp, new_cp, 1)
            elif old_cp_618 in cp_text:
                cp_text = cp_text.replace(old_cp_618, new_cp_618, 1)
            else:
                raise SystemExit("[FATAL] Could not locate csiphy_set_power block in camss-csiphy.c")
            csiphy_c.write_text(cp_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/platform/qcom/camss/camss-csiphy.c (keep clocks warm across close(vfd))")

    # 4c8. Fix CAMSS vfe_get()/vfe_put() so close(/dev/video0) NEVER disables VFE clocks/GDSCs while
    #      CSIPHY/CSID/ISPIF remain active on SM6125 -> 100% eliminates close(vfd) SoC hard reset!
    vfe_c = kernel_dir / "drivers/media/platform/qcom/camss/camss-vfe.c"
    if vfe_c.is_file():
        v_text = vfe_c.read_text(encoding="utf-8")
        if "pchm30_vfe_clk_keep" not in v_text:
            old_vget = (
                "\tif (vfe->power_count == 0) {\n"
                "\t\tret = vfe->res->hw_ops->pm_domain_on(vfe);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_pm_domain;\n\n"
                "\t\tret = pm_runtime_resume_and_get(vfe->camss->dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_domain_off;\n\n"
                "\t\tret = vfe_set_clock_rates(vfe);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_pm_runtime_get;\n\n"
                "\t\tret = camss_enable_clocks(vfe->nclocks, vfe->clock,\n"
                "\t\t\t\t\t  vfe->camss->dev);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_pm_runtime_get;\n\n"
                "\t\tret = vfe_reset(vfe);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_reset;\n"
            )
            new_vget = (
                "\tif (vfe->power_count == 0) {\n"
                "\t\t/* pchm30_vfe_clk_keep: keep VFE clocks & GDSC warm after first open so close(vfd) never resets SoC */\n"
                "\t\tstatic unsigned long pchm30_vfe_on;\n"
                "\t\tif (!(pchm30_vfe_on & BIT(vfe->id))) {\n"
                "\t\t\tret = vfe->res->hw_ops->pm_domain_on(vfe);\n"
                "\t\t\tif (ret < 0)\n"
                "\t\t\t\tgoto error_pm_domain;\n\n"
                "\t\t\tret = pm_runtime_resume_and_get(vfe->camss->dev);\n"
                "\t\t\tif (ret < 0)\n"
                "\t\t\t\tgoto error_domain_off;\n\n"
                "\t\t\tret = vfe_set_clock_rates(vfe);\n"
                "\t\t\tif (ret < 0)\n"
                "\t\t\t\tgoto error_pm_runtime_get;\n\n"
                "\t\t\tret = camss_enable_clocks(vfe->nclocks, vfe->clock,\n"
                "\t\t\t\t\t\t  vfe->camss->dev);\n"
                "\t\t\tif (ret < 0)\n"
                "\t\t\t\tgoto error_pm_runtime_get;\n"
                "\t\t\tpchm30_vfe_on |= BIT(vfe->id);\n"
                "\t\t} else {\n"
                "\t\t\tvfe_set_clock_rates(vfe);\n"
                "\t\t}\n\n"
                "\t\tret = vfe_reset(vfe);\n"
                "\t\tif (ret < 0)\n"
                "\t\t\tgoto error_pm_domain;\n"
            )
            if old_vget not in v_text:
                raise SystemExit("[FATAL] Could not locate vfe_get() block in camss-vfe.c")
            v_text = v_text.replace(old_vget, new_vget, 1)

            old_vput = (
                "\t\tif (vfe->was_streaming) {\n"
                "\t\t\tvfe->was_streaming = 0;\n"
                "\t\t\tvfe->res->hw_ops->vfe_halt(vfe);\n"
                "\t\t}\n"
                "\t\tcamss_disable_clocks(vfe->nclocks, vfe->clock);\n"
                "\t\tpm_runtime_put_sync(vfe->camss->dev);\n"
                "\t\tvfe->res->hw_ops->pm_domain_off(vfe);\n"
            )
            new_vput = (
                "\t\tif (vfe->was_streaming) {\n"
                "\t\t\tvfe->was_streaming = 0;\n"
                "\t\t\tif (vfe->stream_count > 0)\n"
                "\t\t\t\tvfe->res->hw_ops->vfe_halt(vfe);\n"
                "\t\t}\n"
                "\t\t/* pchm30_vfe_clk_keep: skip clock/GDSC disable on close(vfd) */\n"
            )
            if old_vput not in v_text:
                raise SystemExit("[FATAL] Could not locate vfe_put() block in camss-vfe.c")
            v_text = v_text.replace(old_vput, new_vput, 1)

            # Remove unused error_reset label if now unreferenced (-Werror=unused-label safety!)
            old_err_rst = (
                "error_reset:\n"
                "\tcamss_disable_clocks(vfe->nclocks, vfe->clock);\n\n"
            )
            if old_err_rst in v_text:
                v_text = v_text.replace(old_err_rst, "", 1)

            vfe_c.write_text(v_text, encoding="utf-8")
            print("[PASS] Patched drivers/media/platform/qcom/camss/camss-vfe.c (keep VFE clocks & GDSC warm across close(vfd))")

    # 4c9. v46 Power Optimization: Let CAMSS GDSCs (top/vfe0/vfe1) and GPLL4/GPLL5/GPLL8 stay OFF from boot
    #      until camera is actually opened! Patches 4c7/4c8/4c8b already keep CSIPHY/CSID/ISPIF/VFE clocks &
    #      pm_runtime warm after first camera open so close(/dev/video0) never resets SoC, while avoiding
    #      burning 3 GHz-class Alpha PLLs (960/933/806 MHz) + 3 GDSCs 24/7 during normal daily use!
    #      Keep only gcc_ahb2phy_csi_clk (tiny cfg_noc_ahb branch, zero PLL overhead) critical.
    gcc_c = kernel_dir / "drivers/clk/qcom/gcc-sm6125.c"
    if gcc_c.is_file():
        g_text = gcc_c.read_text(encoding="utf-8")
        if "pchm30_camss_gdsc_keep" not in g_text:
            old_csi = '\t\t\t.name = "gcc_ahb2phy_csi_clk",\n\t\t\t.ops = &clk_branch2_ops,\n'
            new_csi = '\t\t\t/* pchm30_camss_gdsc_keep (v46 low-power: only ahb2phy_csi critical; GPLL4/5/8 & CAMSS GDSCs on-demand) */\n\t\t\t.name = "gcc_ahb2phy_csi_clk",\n\t\t\t.flags = CLK_IS_CRITICAL,\n\t\t\t.ops = &clk_branch2_ops,\n'
            if old_csi not in g_text:
                raise SystemExit("[FATAL] Could not locate gcc_ahb2phy_csi_clk in gcc-sm6125.c")
            g_text = g_text.replace(old_csi, new_csi, 1)
            gcc_c.write_text(g_text, encoding="utf-8")
            print("[PASS] Patched drivers/clk/qcom/gcc-sm6125.c (v46 on-demand CAMSS GDSCs & GPLL4/5/8, only ahb2phy_csi critical)")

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
            ctx_before = nl_text[max(0, m_nl.start() - 400) : m_nl.start()]
            feat_expr = (
                "randomness_flag"
                if "randomness_flag" in ctx_before
                else "(is_sched_scan ? NL80211_FEATURE_SCHED_SCAN_RANDOM_MAC_ADDR : NL80211_FEATURE_SCAN_RANDOM_MAC_ADDR)"
            )
            patch_nl = (
                "\t/* pchm30_strip_rand_mac: strip unsupported RANDOM_ADDR flag so Android wificond scans succeed on ath10k_snoc */\n"
                "\tif ((*flags & NL80211_SCAN_FLAG_RANDOM_ADDR) &&\n"
                f"\t    !(wiphy->features & {feat_expr}))\n"
                "\t\t*flags &= ~NL80211_SCAN_FLAG_RANDOM_ADDR;\n"
            )
            nl_text = nl_text[: m_nl.end()] + patch_nl + nl_text[m_nl.end() :]
            nl80211_c.write_text(nl_text, encoding="utf-8")
            print("[PASS] Patched net/wireless/nl80211.c to strip unsupported NL80211_SCAN_FLAG_RANDOM_ADDR gracefully")

    # 4d2. Increase mac80211 IEEE80211_AUTH_MAX_TRIES & IEEE80211_ASSOC_MAX_TRIES from 3 to 8 (zero header/Kconfig churn!)
    #      Dual-band routers with 2.4GHz->5GHz Band Steering (e.g. CMCC routers) intentionally drop the first
    #      3 Auth AND 3 Assoc frames on 2.4GHz and accept on try 4+; stock qcacld-3.0 retries 5-6x while mainline stops at 3.
    mlme_c = kernel_dir / "net/mac80211/mlme.c"
    if mlme_c.is_file():
        mlme_text = mlme_c.read_text(encoding="utf-8")
        changed_mlme = False
        for macro in ("IEEE80211_AUTH_MAX_TRIES", "IEEE80211_ASSOC_MAX_TRIES"):
            target_m = f"#define {macro}\t3\n"
            if target_m in mlme_text:
                mlme_text = mlme_text.replace(target_m, f"#define {macro}\t8\n", 1)
                changed_mlme = True
        if changed_mlme:
            mlme_c.write_text(mlme_text, encoding="utf-8")
            print("[PASS] Bumped IEEE80211_AUTH_MAX_TRIES & IEEE80211_ASSOC_MAX_TRIES 3 -> 8 in net/mac80211/mlme.c")

    # 4e. WCN3990 WLAN.HL.3.0.2 STA vdev_start fix (matches qcacld-3.0 order: WMI_PEER_CREATE(bssid) before WMI_VDEV_START,
    #     plus P2P_DEVICE as WMI_VDEV_TYPE_AP to avoid firmware's "STA + STA not supported" rejection; zero header/Kconfig churn!)
    ath_mac = kernel_dir / "drivers/net/wireless/ath/ath10k/mac.c"
    if ath_mac.is_file():
        am_text = ath_mac.read_text(encoding="utf-8")
        if "pchm30_sta_pre_peer" not in am_text:
            # 1) Pre-create BSSID peer before STA WMI_VDEV_START_REQUEST (and clean up on failure)
            target_m_decl = "\tstruct ath10k *ar = arvif->ar;\n\tstruct wmi_vdev_start_request_arg arg = {};\n\tint ret = 0;\n"
            if target_m_decl not in am_text:
                raise SystemExit("[FATAL] Could not locate ath10k_vdev_start_restart locals in ath10k/mac.c")
            am_text = am_text.replace(
                target_m_decl,
                target_m_decl + "\tbool pchm30_pre_peer = false;\n\tu8 pchm30_pre_addr[ETH_ALEN] = {};\n",
                1,
            )

            target_m = '\tath10k_dbg(ar, ATH10K_DBG_MAC,\n\t\t   "mac vdev %d start center_freq %d phymode %s\\n",\n'
            if target_m not in am_text:
                raise SystemExit("[FATAL] Could not locate mac vdev start dbg in ath10k/mac.c")
            pre_peer_block = (
                "\t/* pchm30_sta_pre_peer: WCN3990 WLAN.HL.3.0.2 requires BSSID peer before STA vdev_start */\n"
                "\tif (arvif->vdev_type == WMI_VDEV_TYPE_STA && !restart &&\n"
                "\t    is_valid_ether_addr(arvif->vif->bss_conf.bssid)) {\n"
                "\t\tstruct ath10k_peer *p;\n"
                "\t\tether_addr_copy(pchm30_pre_addr, arvif->vif->bss_conf.bssid);\n"
                "\t\tspin_lock_bh(&ar->data_lock);\n"
                "\t\tp = ath10k_peer_find(ar, arvif->vdev_id, pchm30_pre_addr);\n"
                "\t\tspin_unlock_bh(&ar->data_lock);\n"
                "\t\tif (!p) {\n"
                "\t\t\tint pret = ath10k_peer_create(ar, arvif->vif, NULL, arvif->vdev_id,\n"
                "\t\t\t\t\t\t      pchm30_pre_addr, WMI_PEER_TYPE_DEFAULT);\n"
                "\t\t\tif (!pret)\n"
                "\t\t\t\tpchm30_pre_peer = true;\n"
                "\t\t\telse\n"
                '\t\t\t\tath10k_warn(ar, "failed to pre-create STA peer %pM on vdev %u: %d\\n",\n'
                "\t\t\t\t\t    pchm30_pre_addr, arvif->vdev_id, pret);\n"
                "\t\t}\n"
                "\t}\n\n"
            )
            am_text = am_text.replace(target_m, pre_peer_block + target_m, 1)

            target_m_err1 = (
                '\tif (ret) {\n'
                '\t\tath10k_warn(ar, "failed to start WMI vdev %i: %d\\n",\n'
                '\t\t\t    arg.vdev_id, ret);\n'
                '\t\treturn ret;\n'
                '\t}\n'
            )
            rep_m_err1 = (
                '\tif (ret) {\n'
                '\t\tath10k_warn(ar, "failed to start WMI vdev %i: %d\\n",\n'
                '\t\t\t    arg.vdev_id, ret);\n'
                '\t\tif (pchm30_pre_peer)\n'
                '\t\t\tath10k_peer_delete(ar, arvif->vdev_id, pchm30_pre_addr);\n'
                '\t\treturn ret;\n'
                '\t}\n'
            )
            if target_m_err1 not in am_text:
                raise SystemExit("[FATAL] Could not locate vdev start err1 in ath10k/mac.c")
            am_text = am_text.replace(target_m_err1, rep_m_err1, 1)

            target_m_err2 = (
                '\tret = ath10k_vdev_setup_sync(ar);\n'
                '\tif (ret) {\n'
                '\t\tath10k_warn(ar,\n'
                '\t\t\t    "failed to synchronize setup for vdev %i restart %d: %d\\n",\n'
                '\t\t\t    arg.vdev_id, restart, ret);\n'
                '\t\treturn ret;\n'
                '\t}\n'
            )
            rep_m_err2 = (
                '\tret = ath10k_vdev_setup_sync(ar);\n'
                '\tif (ret) {\n'
                '\t\tath10k_warn(ar,\n'
                '\t\t\t    "failed to synchronize setup for vdev %i restart %d: %d\\n",\n'
                '\t\t\t    arg.vdev_id, restart, ret);\n'
                '\t\tif (pchm30_pre_peer)\n'
                '\t\t\tath10k_peer_delete(ar, arvif->vdev_id, pchm30_pre_addr);\n'
                '\t\treturn ret;\n'
                '\t}\n'
            )
            if target_m_err2 not in am_text:
                raise SystemExit("[FATAL] Could not locate vdev start err2 in ath10k/mac.c")
            am_text = am_text.replace(target_m_err2, rep_m_err2, 1)

            # 2) Use WMI_VDEV_TYPE_AP for P2P_DEVICE (matches qcacld-3.0, prevents STA+STA rejection)
            target_p2p = (
                "\tcase NL80211_IFTYPE_P2P_DEVICE:\n"
                "\t\tarvif->vdev_type = WMI_VDEV_TYPE_STA;\n"
            )
            if target_p2p not in am_text:
                raise SystemExit("[FATAL] Could not locate NL80211_IFTYPE_P2P_DEVICE in ath10k/mac.c")
            rep_p2p = (
                "\tcase NL80211_IFTYPE_P2P_DEVICE:\n"
                "\t\tarvif->vdev_type = WMI_VDEV_TYPE_AP;\n"
            )
            am_text = am_text.replace(target_p2p, rep_p2p, 1)

            # 3) Clean up any orphan unbound STA pre-peer before vdev_delete in ath10k_remove_interface
            target_vd = "\tret = ath10k_wmi_vdev_delete(ar, arvif->vdev_id);\n"
            if target_vd not in am_text:
                raise SystemExit("[FATAL] Could not locate ath10k_wmi_vdev_delete in ath10k/mac.c")
            rep_vd = (
                "\tif (arvif->vdev_type == WMI_VDEV_TYPE_STA) {\n"
                "\t\tfor (;;) {\n"
                "\t\t\tu8 orphan[ETH_ALEN];\n"
                "\t\t\tbool found = false;\n"
                "\t\t\tspin_lock_bh(&ar->data_lock);\n"
                "\t\t\tlist_for_each_entry(peer, &ar->peers, list) {\n"
                "\t\t\t\tif (peer->vdev_id == arvif->vdev_id && !peer->sta) {\n"
                "\t\t\t\t\tether_addr_copy(orphan, peer->addr);\n"
                "\t\t\t\t\tfound = true;\n"
                "\t\t\t\t\tbreak;\n"
                "\t\t\t\t}\n"
                "\t\t\t}\n"
                "\t\t\tspin_unlock_bh(&ar->data_lock);\n"
                "\t\t\tif (!found || ath10k_peer_delete(ar, arvif->vdev_id, orphan))\n"
                "\t\t\t\tbreak;\n"
                "\t\t}\n"
                "\t}\n"
                + target_vd
            )
            am_text = am_text.replace(target_vd, rep_vd, 1)

            # 4) Reuse pre-created BSSID peer in ath10k_sta_state (NOTEXIST -> NONE)
            target_ss = (
                "\t\tret = ath10k_peer_create(ar, vif, sta, arvif->vdev_id,\n"
                "\t\t\t\t\t sta->addr, peer_type);\n"
            )
            if target_ss not in am_text:
                raise SystemExit("[FATAL] Could not locate ath10k_peer_create in ath10k_sta_state")
            rep_ss = (
                "\t\t{\n"
                "\t\t\tbool pre_exists = false;\n"
                "\t\t\tspin_lock_bh(&ar->data_lock);\n"
                "\t\t\tpeer = ath10k_peer_find(ar, arvif->vdev_id, sta->addr);\n"
                "\t\t\tif (peer) {\n"
                "\t\t\t\tpeer->vif = vif;\n"
                "\t\t\t\tpeer->sta = sta;\n"
                "\t\t\t\tpre_exists = true;\n"
                "\t\t\t}\n"
                "\t\t\tspin_unlock_bh(&ar->data_lock);\n"
                "\t\t\tif (pre_exists)\n"
                "\t\t\t\tret = 0;\n"
                "\t\t\telse\n"
                "\t\t\t\tret = ath10k_peer_create(ar, vif, sta, arvif->vdev_id,\n"
                "\t\t\t\t\t\t\t sta->addr, peer_type);\n"
                "\t\t}\n"
            )
            am_text = am_text.replace(target_ss, rep_ss, 1)

            # 5) Clean up any orphan unbound STA pre-peer after ath10k_vdev_stop in unassign_vif_chanctx
            target_un = "\tarvif->is_started = false;\n\n\tmutex_unlock(&ar->conf_mutex);\n"
            if target_un not in am_text:
                raise SystemExit("[FATAL] Could not locate unassign_vif_chanctx tail in ath10k/mac.c")
            rep_un = (
                "\tarvif->is_started = false;\n\n"
                "\tif (arvif->vdev_type == WMI_VDEV_TYPE_STA) {\n"
                "\t\tfor (;;) {\n"
                "\t\t\tstruct ath10k_peer *p;\n"
                "\t\t\tu8 orphan[ETH_ALEN];\n"
                "\t\t\tbool found = false;\n"
                "\t\t\tspin_lock_bh(&ar->data_lock);\n"
                "\t\t\tlist_for_each_entry(p, &ar->peers, list) {\n"
                "\t\t\t\tif (p->vdev_id == arvif->vdev_id && !p->sta) {\n"
                "\t\t\t\t\tether_addr_copy(orphan, p->addr);\n"
                "\t\t\t\t\tfound = true;\n"
                "\t\t\t\t\tbreak;\n"
                "\t\t\t\t}\n"
                "\t\t\t}\n"
                "\t\t\tspin_unlock_bh(&ar->data_lock);\n"
                "\t\t\tif (!found || ath10k_peer_delete(ar, arvif->vdev_id, orphan))\n"
                "\t\t\t\tbreak;\n"
                "\t\t}\n"
                "\t}\n\n"
                "\tmutex_unlock(&ar->conf_mutex);\n"
            )
            am_text = am_text.replace(target_un, rep_un, 1)

            ath_mac.write_text(am_text, encoding="utf-8")
            print("[PASS] Applied clean WCN3990 WLAN.HL.3.0.2 STA pre-peer + P2P_DEVICE fix to drivers/net/wireless/ath/ath10k/mac.c")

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

    # 6. v44 Standby Power Optimization: SM6125 SMD-RPM SLEEP_STATE=0 handoff!
    #    Upstream clk-smd-rpm.c hands off all non-branch bus/interconnect clocks (BIMC/LPDDR4X, SNOC, CNOC,
    #    MMRT, MMNRT, QUP, etc.) at INT_MAX in BOTH ACTIVE_STATE and SLEEP_STATE.
    #    Voting 0 for QCOM_SMD_RPM_SLEEP_STATE lets the Qualcomm RPM firmware drop bus/memory/rail votes
    #    atomically in hardware whenever all 8 CPUs enter PSCI power collapse, and restore ACTIVE_STATE
    #    atomically in hardware BEFORE waking any CPU (zero DPU/MMRT NoC race on screen wake!).
    rpm_clk_c = kernel_dir / "drivers/clk/qcom/clk-smd-rpm.c"
    if rpm_clk_c.is_file():
        rc_text = rpm_clk_c.read_text(encoding="utf-8")
        if "pchm30_sleep_state_zero" not in rc_text:
            old_handoff = (
                "static int clk_smd_rpm_handoff(const struct clk_smd_rpm *r)\n"
                "{\n"
                "\tint ret;\n"
                "\tstruct clk_smd_rpm_req req = {\n"
                "\t\t.key = cpu_to_le32(r->rpm_key),\n"
                "\t\t.nbytes = cpu_to_le32(sizeof(u32)),\n"
                "\t\t.value = cpu_to_le32(r->branch ? 1 : INT_MAX),\n"
                "\t};\n"
                "\n"
                "\tret = qcom_rpm_smd_write(rpmcc_smd_rpm, QCOM_SMD_RPM_ACTIVE_STATE,\n"
                "\t\t\t\t r->rpm_res_type, r->rpm_clk_id, &req,\n"
                "\t\t\t\t sizeof(req));\n"
                "\tif (ret)\n"
                "\t\treturn ret;\n"
                "\tret = qcom_rpm_smd_write(rpmcc_smd_rpm, QCOM_SMD_RPM_SLEEP_STATE,\n"
                "\t\t\t\t r->rpm_res_type, r->rpm_clk_id, &req,\n"
                "\t\t\t\t sizeof(req));\n"
                "\tif (ret)\n"
                "\t\treturn ret;\n"
                "\n"
                "\treturn 0;\n"
                "}\n"
            )
            new_handoff = (
                "static int clk_smd_rpm_handoff(const struct clk_smd_rpm *r)\n"
                "{\n"
                "\tint ret;\n"
                "\tstruct clk_smd_rpm_req req = {\n"
                "\t\t.key = cpu_to_le32(r->rpm_key),\n"
                "\t\t.nbytes = cpu_to_le32(sizeof(u32)),\n"
                "\t\t.value = cpu_to_le32(r->branch ? 1 : INT_MAX),\n"
                "\t};\n"
                "\tstruct clk_smd_rpm_req sleep_req = req;\n\n"
                "\t/* pchm30_sleep_state_zero: let RPM drop bus/memory rails during APSS PSCI sleep */\n"
                "\tif (!r->branch && of_machine_is_compatible(\"oppo,pchm30\"))\n"
                "\t\tsleep_req.value = cpu_to_le32(0);\n\n"
                "\tret = qcom_rpm_smd_write(rpmcc_smd_rpm, QCOM_SMD_RPM_ACTIVE_STATE,\n"
                "\t\t\t\t r->rpm_res_type, r->rpm_clk_id, &req,\n"
                "\t\t\t\t sizeof(req));\n"
                "\tif (ret)\n"
                "\t\treturn ret;\n"
                "\tret = qcom_rpm_smd_write(rpmcc_smd_rpm, QCOM_SMD_RPM_SLEEP_STATE,\n"
                "\t\t\t\t r->rpm_res_type, r->rpm_clk_id, &sleep_req,\n"
                "\t\t\t\t sizeof(sleep_req));\n"
                "\tif (ret)\n"
                "\t\treturn ret;\n"
                "\n"
                "\treturn 0;\n"
                "}\n"
            )
            if old_handoff not in rc_text:
                raise SystemExit("[FATAL] Could not locate clk_smd_rpm_handoff() in drivers/clk/qcom/clk-smd-rpm.c")
            rc_text = rc_text.replace(old_handoff, new_handoff, 1)
            rpm_clk_c.write_text(rc_text, encoding="utf-8")
            print("[PASS] Patched drivers/clk/qcom/clk-smd-rpm.c (pchm30_sleep_state_zero: hardware-atomic RPM SLEEP_STATE=0)")

    # 7. v43 Critical Fix: Upstream Linux 6.12 msm/dpu recursive mutex self-deadlock on screen wake!
    #    When 5e01000.display-controller runtime-suspends during screen-off sleep, waking the screen calls:
    #      dpu_encoder_virt_atomic_enable() [locks dpu_enc->enc_lock]
    #        -> dpu_encoder_resource_control() -> pm_runtime_get_sync() -> dpu_runtime_resume()
    #          -> dpu_encoder_virt_runtime_resume() [locks dpu_enc->enc_lock AGAIN -> permanent D-state deadlock!]
    #    Using mutex_trylock() in dpu_encoder_virt_runtime_resume() avoids recursive self-deadlock cleanly
    #    (dpu_enc->enabled is false during atomic_enable/disable anyway and atomic_enable runs _enable_helper right after).
    dpu_enc_c = kernel_dir / "drivers/gpu/drm/msm/disp/dpu1/dpu_encoder.c"
    if dpu_enc_c.is_file():
        de_text = dpu_enc_c.read_text(encoding="utf-8")
        if "pchm30_dpu_deadlock_fix" not in de_text:
            old_rr = (
                "void dpu_encoder_virt_runtime_resume(struct drm_encoder *drm_enc)\n"
                "{\n"
                "\tstruct dpu_encoder_virt *dpu_enc = to_dpu_encoder_virt(drm_enc);\n"
                "\n"
                "\tmutex_lock(&dpu_enc->enc_lock);\n"
            )
            new_rr = (
                "void dpu_encoder_virt_runtime_resume(struct drm_encoder *drm_enc)\n"
                "{\n"
                "\tstruct dpu_encoder_virt *dpu_enc = to_dpu_encoder_virt(drm_enc);\n"
                "\n"
                "\t/* pchm30_dpu_deadlock_fix: prevent recursive enc_lock deadlock from atomic_enable/disable -> pm_runtime_get_sync */\n"
                "\tif (!mutex_trylock(&dpu_enc->enc_lock))\n"
                "\t\treturn;\n"
            )
            if old_rr not in de_text:
                raise SystemExit("[FATAL] Could not locate dpu_encoder_virt_runtime_resume() in dpu_encoder.c")
            de_text = de_text.replace(old_rr, new_rr, 1)
            dpu_enc_c.write_text(de_text, encoding="utf-8")
            print("[PASS] Patched drivers/gpu/drm/msm/disp/dpu1/dpu_encoder.c (fixed recursive enc_lock wake deadlock)")

    # 8. Linux 6.18 Upstream Regression Fix: dsi_phy_driver_probe() switched from explicit
    #    msm_clk_get("iface") + dsi_phy_enable_resource()/disable_resource() to pm_clk_add("iface") +
    #    dsi_phy_pm_ops (pm_clk_suspend/resume). On SM6125, pm_clk_add() silently swallows -EPROBE_DEFER
    #    so DISP_CC_MDSS_AHB_CLK is never enabled (breaking 14nm DSI PLL + pclk0 RCG + DCS writes),
    #    while pm_clk_resume() under genpd/CCF deadlocks probe. Restore the proven 6.12
    #    phy->ahb_clk + dsi_phy_enable_resource()/dsi_phy_disable_resource() flow cleanly!
    dsi_phy_h = kernel_dir / "drivers/gpu/drm/msm/dsi/phy/dsi_phy.h"
    dsi_phy_c = kernel_dir / "drivers/gpu/drm/msm/dsi/phy/dsi_phy.c"
    if dsi_phy_h.is_file() and dsi_phy_c.is_file():
        dph_text = dsi_phy_h.read_text(encoding="utf-8")
        dp_text = dsi_phy_c.read_text(encoding="utf-8")
        if "pchm30_dsi_phy_612_res" not in dp_text and 'pm_clk_add(dev, "iface")' in dp_text:
            if "struct clk *ahb_clk;" not in dph_text:
                anchor_h = "\tstruct regulator_bulk_data *supplies;\n"
                if anchor_h not in dph_text:
                    raise SystemExit("[FATAL] Could not locate supplies in dsi_phy.h")
                dph_text = dph_text.replace(
                    anchor_h,
                    anchor_h + "\tstruct clk *ahb_clk;\n",
                    1,
                )
                dsi_phy_h.write_text(dph_text, encoding="utf-8")

            if "#include <linux/clk.h>" not in dp_text:
                dp_text = dp_text.replace(
                    "#include <linux/clk-provider.h>\n",
                    "#include <linux/clk.h>\n#include <linux/clk-provider.h>\n",
                    1,
                )

            old_probe_pm = (
                '\tplatform_set_drvdata(pdev, phy);\n'
                '\n'
                '\tret = devm_pm_runtime_enable(dev);\n'
                '\tif (ret)\n'
                '\t\treturn ret;\n'
                '\n'
                '\tret = devm_pm_clk_create(dev);\n'
                '\tif (ret)\n'
                '\t\treturn ret;\n'
                '\n'
                '\tret = pm_clk_add(dev, "iface");\n'
                '\tif (ret < 0)\n'
                '\t\treturn dev_err_probe(dev, ret, "Unable to get iface clk\\n");\n'
                '\n'
                '\tif (phy->cfg->ops.pll_init) {\n'
                '\t\tret = phy->cfg->ops.pll_init(phy);\n'
                '\t\tif (ret)\n'
                '\t\t\treturn dev_err_probe(dev, ret,\n'
                '\t\t\t\t\t     "PLL init failed; need separate clk driver\\n");\n'
                '\t}\n'
                '\n'
                '\tret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,\n'
                '\t\t\t\t     phy->provided_clocks);\n'
                '\tif (ret)\n'
                '\t\treturn dev_err_probe(dev, ret,\n'
                '\t\t\t\t     "Failed to register clk provider\\n");\n'
                '\n'
                '\treturn 0;\n'
                '}\n'
                '\n'
                'static const struct dev_pm_ops dsi_phy_pm_ops = {\n'
                '\tSET_RUNTIME_PM_OPS(pm_clk_suspend, pm_clk_resume, NULL)\n'
                '};\n'
                '\n'
                'static struct platform_driver dsi_phy_platform_driver = {\n'
                '\t.probe      = dsi_phy_driver_probe,\n'
                '\t.driver     = {\n'
                '\t\t.name   = "msm_dsi_phy",\n'
                '\t\t.of_match_table = dsi_phy_dt_match,\n'
                '\t\t.pm = &dsi_phy_pm_ops,\n'
                '\t},\n'
                '};\n'
            )
            new_probe_pm = (
                '\t/* pchm30_dsi_phy_612_res: restore proven 6.12 explicit ahb_clk + runtime PM flow */\n'
                '\tphy->ahb_clk = msm_clk_get(pdev, "iface");\n'
                '\tif (IS_ERR(phy->ahb_clk))\n'
                '\t\treturn dev_err_probe(dev, PTR_ERR(phy->ahb_clk), "Unable to get ahb clk\\n");\n'
                '\n'
                '\tret = devm_pm_runtime_enable(dev);\n'
                '\tif (ret)\n'
                '\t\treturn ret;\n'
                '\n'
                '\tret = pm_runtime_resume_and_get(dev);\n'
                '\tif (ret)\n'
                '\t\treturn ret;\n'
                '\tret = clk_prepare_enable(phy->ahb_clk);\n'
                '\tif (ret) {\n'
                '\t\tpm_runtime_put_sync(dev);\n'
                '\t\treturn ret;\n'
                '\t}\n'
                '\n'
                '\tif (phy->cfg->ops.pll_init) {\n'
                '\t\tret = phy->cfg->ops.pll_init(phy);\n'
                '\t\tif (ret) {\n'
                '\t\t\tclk_disable_unprepare(phy->ahb_clk);\n'
                '\t\t\tpm_runtime_put(dev);\n'
                '\t\t\treturn dev_err_probe(dev, ret,\n'
                '\t\t\t\t\t     "PLL init failed; need separate clk driver\\n");\n'
                '\t\t}\n'
                '\t}\n'
                '\n'
                '\tret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,\n'
                '\t\t\t\t     phy->provided_clocks);\n'
                '\tclk_disable_unprepare(phy->ahb_clk);\n'
                '\tpm_runtime_put(dev);\n'
                '\tif (ret)\n'
                '\t\treturn dev_err_probe(dev, ret,\n'
                '\t\t\t\t     "Failed to register clk provider\\n");\n'
                '\n'
                '\tplatform_set_drvdata(pdev, phy);\n'
                '\treturn 0;\n'
                '}\n'
                '\n'
                'static struct platform_driver dsi_phy_platform_driver = {\n'
                '\t.probe      = dsi_phy_driver_probe,\n'
                '\t.driver     = {\n'
                '\t\t.name   = "msm_dsi_phy",\n'
                '\t\t.of_match_table = dsi_phy_dt_match,\n'
                '\t},\n'
                '};\n'
            )
            if old_probe_pm not in dp_text:
                raise SystemExit("[FATAL] Could not locate dsi_phy_driver_probe pm_clk block in dsi_phy.c")
            dp_text = dp_text.replace(old_probe_pm, new_probe_pm, 1)

            old_en = (
                '\tret = pm_runtime_resume_and_get(dev);\n'
                '\tif (ret) {\n'
                '\t\tDRM_DEV_ERROR(dev, "%s: resume failed, %d\\n",\n'
                '\t\t\t__func__, ret);\n'
                '\t\tgoto res_en_fail;\n'
                '\t}\n'
            )
            new_en = (
                '\tret = pm_runtime_resume_and_get(dev);\n'
                '\tif (ret) {\n'
                '\t\tDRM_DEV_ERROR(dev, "%s: resume failed, %d\\n",\n'
                '\t\t\t__func__, ret);\n'
                '\t\tgoto res_en_fail;\n'
                '\t}\n'
                '\tret = clk_prepare_enable(phy->ahb_clk);\n'
                '\tif (ret) {\n'
                '\t\tDRM_DEV_ERROR(dev, "%s: ahb clk enable failed, %d\\n", __func__, ret);\n'
                '\t\tpm_runtime_put_sync(dev);\n'
                '\t\tgoto res_en_fail;\n'
                '\t}\n'
            )
            if old_en not in dp_text:
                raise SystemExit("[FATAL] Could not locate msm_dsi_phy_enable resume block in dsi_phy.c")
            dp_text = dp_text.replace(old_en, new_en, 1)

            old_en_err = (
                'reg_en_fail:\n'
                '\tpm_runtime_put(dev);\n'
            )
            new_en_err = (
                'reg_en_fail:\n'
                '\tclk_disable_unprepare(phy->ahb_clk);\n'
                '\tpm_runtime_put(dev);\n'
            )
            if old_en_err not in dp_text:
                raise SystemExit("[FATAL] Could not locate reg_en_fail in dsi_phy.c")
            dp_text = dp_text.replace(old_en_err, new_en_err, 1)

            old_dis = (
                '\tregulator_bulk_disable(phy->cfg->num_regulators, phy->supplies);\n'
                '\tpm_runtime_put(&phy->pdev->dev);\n'
            )
            new_dis = (
                '\tregulator_bulk_disable(phy->cfg->num_regulators, phy->supplies);\n'
                '\tclk_disable_unprepare(phy->ahb_clk);\n'
                '\tpm_runtime_put(&phy->pdev->dev);\n'
            )
            if old_dis not in dp_text:
                raise SystemExit("[FATAL] Could not locate msm_dsi_phy_disable put in dsi_phy.c")
            dp_text = dp_text.replace(old_dis, new_dis, 1)

            dsi_phy_c.write_text(dp_text, encoding="utf-8")
            print("[PASS] Patched drivers/gpu/drm/msm/dsi/phy/dsi_phy.{h,c} (restored proven 6.12 explicit ahb_clk + RPM flow)")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel-dir", type=Path, required=True)
    ap.add_argument("--dtb", type=Path, required=True)
    args = ap.parse_args()
    inject(args.kernel_dir, args.dtb)


if __name__ == "__main__":
    main()
