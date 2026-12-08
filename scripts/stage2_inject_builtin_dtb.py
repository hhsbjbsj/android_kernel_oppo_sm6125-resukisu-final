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
#include <linux/reboot.h>
#include <linux/workqueue.h>

static unsigned int auto_reboot_sec;
module_param(auto_reboot_sec, uint, 0644);
MODULE_PARM_DESC(auto_reboot_sec, "Auto warm-reboot after N seconds for Stage 2 pstore capture (0=off)");

static struct delayed_work pchm30_reboot_work;

static void pchm30_auto_reboot_fn(struct work_struct *work)
{
\tif (!auto_reboot_sec)
\t\treturn;
\tpr_emerg("pchm30_stage2_watchdog: %u s elapsed, triggering clean warm-reboot to preserve ramoops!\\n",
\t\t auto_reboot_sec);
\tkernel_restart(NULL);
}

static int __init pchm30_stage2_watchdog_init(void)
{
\tif (!auto_reboot_sec)
\t\treturn 0;
\tpr_info("pchm30_stage2_watchdog: armed for %u seconds (write 0 to disarm)\\n",
\t\tauto_reboot_sec);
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
static u8 pchm30_fdt_buf[128 * 1024] __initdata __aligned(8);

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

    anchor = "static void __init setup_machine_fdt(phys_addr_t dt_phys)\n{"
    if anchor not in text:
        raise SystemExit("[FATAL] Could not locate setup_machine_fdt() in arch/arm64/kernel/setup.c")

    new_fn_head = HELPER_BLOCK + "\n" + anchor + """
\tvoid *pchm30_dt;"""
    text = text.replace(anchor, new_fn_head, 1)

    scan_old = """\tif (dt_virt)
\t\tmemblock_reserve(dt_phys, size);

\tif (!dt_virt || !early_init_dt_scan(dt_virt)) {"""

    scan_new = """\tpchm30_dt = pchm30_override_fdt(dt_virt);
\tif (pchm30_dt) {
\t\tdt_virt = pchm30_dt;
\t} else if (dt_virt) {
\t\tmemblock_reserve(dt_phys, size);
\t}

\tif (!dt_virt || !early_init_dt_scan(dt_virt)) {"""

    if scan_old not in text:
        raise SystemExit("[FATAL] Could not locate early_init_dt_scan() call in setup_machine_fdt()")
    text = text.replace(scan_old, scan_new, 1)

    ro_old = "\t/* Early fixups are done, map the FDT as read-only now */\n\tfixmap_remap_fdt(dt_phys, &size, PAGE_KERNEL_RO);"
    ro_new = "\t/* Early fixups are done, map the bootloader FDT as read-only if still active */\n\tif (!pchm30_dt)\n\t\tfixmap_remap_fdt(dt_phys, &size, PAGE_KERNEL_RO);"
    if ro_old not in text:
        raise SystemExit("[FATAL] Could not locate PAGE_KERNEL_RO remap in setup_machine_fdt()")
    text = text.replace(ro_old, ro_new, 1)

    setup_c.write_text(text, encoding="utf-8")
    print(f"[PASS] Injected built-in PCHM30 DTB ({compiled_dtb.stat().st_size} B) + warm-reboot watchdog into arch/arm64/kernel/")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel-dir", type=Path, required=True)
    ap.add_argument("--dtb", type=Path, required=True)
    args = ap.parse_args()
    inject(args.kernel_dir, args.dtb)


if __name__ == "__main__":
    main()
