#!/usr/bin/env bash
# Port selected stability and responsiveness improvements from xiaomi_nabu_sukisu (4.14):
# - Adreno A6xx (Adreno 610) CCU flush-before-invalidate + pre-retire WFI (eb031be288)
# - CONFIG_PELT_UTIL_HALFLIFE_16=y (16ms PELT ramp-up/decay)
# - Scheduler low-latency tuning (features.h NEXT_BUDDY + fair.c latency/granularity)
# - cpu-boost.c DRM wake boost + mutex/expiry hardening (a7827a5ab0)
# - mm/page_alloc.c direct reclaim stall mitigation (ee7af49b87)
# - Adreno GPU devfreq 60Hz-balanced tuning (derived from 5724196337)
set -Eeuo pipefail

KERNEL_DIR="${KERNEL_DIR:-$GITHUB_WORKSPACE/$KERNEL_REL}"
cd "$KERNEL_DIR"
export NABU_PORT_PROOF="${GITHUB_WORKSPACE:-.}/nabu-perf-stability-proof.txt"

python3 -u - <<'PY'
from pathlib import Path
import os

proof = []

# 1. Adreno A6xx CCU flush-before-invalidate (drivers/gpu/msm/adreno_a6xx.c)
a6_path = Path("drivers/gpu/msm/adreno_a6xx.c")
a6 = a6_path.read_text(encoding="utf-8")
old_ccu = (
    "static unsigned int a6xx_ccu_invalidate(struct adreno_device *adreno_dev,\n"
    "\tunsigned int *cmds)\n"
    "{\n"
    "\t/* CCU_INVALIDATE_DEPTH */\n"
    "\t*cmds++ = cp_packet(adreno_dev, CP_EVENT_WRITE, 1);\n"
    "\t*cmds++ = 24;\n\n"
    "\t/* CCU_INVALIDATE_COLOR */\n"
    "\t*cmds++ = cp_packet(adreno_dev, CP_EVENT_WRITE, 1);\n"
    "\t*cmds++ = 25;\n\n"
    "\treturn 4;\n"
    "}"
)
new_ccu = (
    "static unsigned int a6xx_ccu_invalidate(struct adreno_device *adreno_dev,\n"
    "\tunsigned int *cmds)\n"
    "{\n"
    "\tstruct kgsl_device *device = KGSL_DEVICE(adreno_dev);\n"
    "\tuint64_t scratch = MEMSTORE_ID_GPU_ADDR(device, KGSL_MEMSTORE_GLOBAL,\n"
    "\t\t\tref_wait_ts);\n"
    "\tunsigned int *start = cmds;\n"
    "\tint i;\n\n"
    "\t/*\n"
    "\t * Invalidate while the CCU still holds dirty lines does not retire\n"
    "\t * the write. Flush first. The seqno packet is what makes\n"
    "\t * PC_CCU_FLUSH_*_TS complete. ref_wait_ts is not consumed on a6xx.\n"
    "\t */\n"
    "\tfor (i = 0; i < 2; i++) {\n"
    "\t\t*cmds++ = cp_packet(adreno_dev, CP_EVENT_WRITE, 4);\n"
    "\t\t*cmds++ = 0x1c + i; /* DEPTH_TS, then COLOR_TS */\n"
    "\t\tcmds += cp_gpuaddr(adreno_dev, cmds, scratch);\n"
    "\t\t*cmds++ = 0;\n"
    "\t}\n\n"
    "\t/* CCU_INVALIDATE_DEPTH, then CCU_INVALIDATE_COLOR */\n"
    "\tfor (i = 0; i < 2; i++) {\n"
    "\t\t*cmds++ = cp_packet(adreno_dev, CP_EVENT_WRITE, 1);\n"
    "\t\t*cmds++ = 24 + i;\n"
    "\t}\n\n"
    "\treturn cmds - start;\n"
    "}"
)
if new_ccu not in a6:
    if old_ccu not in a6:
        raise SystemExit("cannot find a6xx_ccu_invalidate anchor in drivers/gpu/msm/adreno_a6xx.c")
    a6 = a6.replace(old_ccu, new_ccu, 1)
    a6_path.write_text(a6, encoding="utf-8")
    print("[PASS] drivers/gpu/msm/adreno_a6xx.c: applied A6xx CCU flush-before-invalidate", flush=True)

# 2. Adreno A6xx ringbuffer ordering + dwords sizing (drivers/gpu/msm/adreno_ringbuffer.c)
rb_path = Path("drivers/gpu/msm/adreno_ringbuffer.c")
rb = rb_path.read_text(encoding="utf-8")

rb_hunk1_old = (
    "\t/* For HLSQ updates below */\n"
    "\tif (adreno_is_a4xx(adreno_dev) || adreno_is_a3xx(adreno_dev))\n"
    "\t\ttotal_sizedwords += 4;\n"
)
rb_hunk1_new = rb_hunk1_old + (
    "\n\t/*\n"
    "\t * a6xx CCU flush is not ordered with CACHE_FLUSH_TS. Turnip frees\n"
    "\t * the BO on that timestamp, and CCU then writes it.\n"
    "\t */\n"
    "\tif (adreno_is_a6xx(adreno_dev))\n"
    "\t\ttotal_sizedwords += 2;\n"
)
if "a6xx CCU flush is not ordered with CACHE_FLUSH_TS" not in rb:
    if rb_hunk1_old not in rb:
        raise SystemExit("cannot find total_sizedwords anchor in drivers/gpu/msm/adreno_ringbuffer.c")
    rb = rb.replace(rb_hunk1_old, rb_hunk1_new, 1)

rb_hunk2_old = (
    "\tif (adreno_is_a5xx(adreno_dev))\n"
    "\t\tringcmds += cp_mem_write(adreno_dev, ringcmds,\n"
    "\t\t\t\tMEMSTORE_ID_GPU_ADDR(device,\n"
    "\t\t\t\tKGSL_MEMSTORE_GLOBAL,\n"
    "\t\t\t\tref_wait_ts), ++_seq_cnt);\n"
)
rb_hunk2_new = rb_hunk2_old + (
    "\n\tif (adreno_is_a6xx(adreno_dev)) {\n"
    "\t\t*ringcmds++ = cp_packet(adreno_dev, CP_WAIT_MEM_WRITES, 0);\n"
    "\t\tringcmds += cp_wait_for_idle(adreno_dev, ringcmds);\n"
    "\t}\n"
)
if "if (adreno_is_a6xx(adreno_dev)) {\n\t\t*ringcmds++ = cp_packet(adreno_dev, CP_WAIT_MEM_WRITES, 0);" not in rb:
    if rb_hunk2_old not in rb:
        raise SystemExit("cannot find ref_wait_ts anchor in drivers/gpu/msm/adreno_ringbuffer.c")
    rb = rb.replace(rb_hunk2_old, rb_hunk2_new, 1)

rb_hunk3_old = "\tif (gpudev->ccu_invalidate)\n\t\tdwords += 4;\n"
rb_hunk3_new = "\tif (gpudev->ccu_invalidate)\n\t\tdwords += 14;\n"
if rb_hunk3_new not in rb:
    if rb_hunk3_old not in rb:
        raise SystemExit("cannot find ccu_invalidate dwords anchor in drivers/gpu/msm/adreno_ringbuffer.c")
    rb = rb.replace(rb_hunk3_old, rb_hunk3_new, 1)

rb_path.write_text(rb, encoding="utf-8")
print("[PASS] drivers/gpu/msm/adreno_ringbuffer.c: applied A6xx CCU retire sync + 14-dword sizing", flush=True)
proof.append("adreno_a6xx_ccu_flush=applied")

# 3. Scheduler low-latency tuning (kernel/sched/features.h & kernel/sched/fair.c)
feat_path = Path("kernel/sched/features.h")
feat = feat_path.read_text(encoding="utf-8")
for old, new in (
    ("SCHED_FEAT(GENTLE_FAIR_SLEEPERS, true)", "SCHED_FEAT(GENTLE_FAIR_SLEEPERS, false)"),
    ("SCHED_FEAT(START_DEBIT, true)", "SCHED_FEAT(START_DEBIT, false)"),
    ("SCHED_FEAT(NEXT_BUDDY, false)", "SCHED_FEAT(NEXT_BUDDY, true)"),
):
    if new not in feat:
        if old not in feat:
            raise SystemExit(f"cannot find {old!r} in kernel/sched/features.h")
        feat = feat.replace(old, new, 1)
feat_path.write_text(feat, encoding="utf-8")

fair_path = Path("kernel/sched/fair.c")
fair = fair_path.read_text(encoding="utf-8")
for old, new in (
    ("unsigned int sysctl_sched_latency\t\t\t= 6000000ULL;", "unsigned int sysctl_sched_latency\t\t\t= 4000000ULL;"),
    ("unsigned int normalized_sysctl_sched_latency\t\t= 6000000ULL;", "unsigned int normalized_sysctl_sched_latency\t\t= 4000000ULL;"),
    ("enum sched_tunable_scaling sysctl_sched_tunable_scaling = SCHED_TUNABLESCALING_LOG;", "enum sched_tunable_scaling sysctl_sched_tunable_scaling = SCHED_TUNABLESCALING_NONE;"),
    ("unsigned int sysctl_sched_min_granularity\t\t= 750000ULL;", "unsigned int sysctl_sched_min_granularity\t\t= 500000ULL;"),
    ("unsigned int normalized_sysctl_sched_min_granularity\t= 750000ULL;", "unsigned int normalized_sysctl_sched_min_granularity\t= 500000ULL;"),
    ("unsigned int sysctl_sched_wakeup_granularity\t\t= 1000000UL;", "unsigned int sysctl_sched_wakeup_granularity\t\t= 250000UL;"),
    ("unsigned int normalized_sysctl_sched_wakeup_granularity\t= 1000000UL;", "unsigned int normalized_sysctl_sched_wakeup_granularity\t= 250000UL;"),
    ("const_debug unsigned int sysctl_sched_migration_cost\t= 500000UL;", "const_debug unsigned int sysctl_sched_migration_cost\t= 200000UL;"),
):
    if new not in fair:
        if old not in fair:
            raise SystemExit(f"cannot find {old!r} in kernel/sched/fair.c")
        fair = fair.replace(old, new, 1)
fair_path.write_text(fair, encoding="utf-8")
print("[PASS] kernel/sched/features.h & fair.c: applied low-latency interactive scheduling tuning", flush=True)
proof.append("sched_low_latency_tuning=applied")

# 4. Memory reclaim watermark tuning (mm/page_alloc.c)
pa_path = Path("mm/page_alloc.c")
pa = pa_path.read_text(encoding="utf-8")
for old, new in (
    ("int watermark_scale_factor = 10;", "int watermark_scale_factor = 150;"),
    ("int extra_free_kbytes = 0;", "int extra_free_kbytes = 24576;"),
):
    if new not in pa:
        if old not in pa:
            raise SystemExit(f"cannot find {old!r} in mm/page_alloc.c")
        pa = pa.replace(old, new, 1)
pa_path.write_text(pa, encoding="utf-8")
print("[PASS] mm/page_alloc.c: watermark_scale_factor=150 extra_free_kbytes=24576", flush=True)
proof.append("mm_reclaim_watermarks=150_24576")

# 5. Adreno GPU devfreq tuning (60Hz-balanced for PCHM30)
atz_path = Path("drivers/devfreq/governor_msm_adreno_tz.c")
atz = atz_path.read_text(encoding="utf-8")
for old, new in (
    ("#define FLOOR\t\t        5000", "#define FLOOR\t\t        3500"),
    ("#define CEILING\t\t\t50000", "#define CEILING\t\t\t30000"),
):
    if new not in atz:
        if old not in atz:
            raise SystemExit(f"cannot find {old!r} in drivers/devfreq/governor_msm_adreno_tz.c")
        atz = atz.replace(old, new, 1)
atz_path.write_text(atz, encoding="utf-8")

kp_path = Path("drivers/gpu/msm/kgsl_pwrscale.h")
kp = kp_path.read_text(encoding="utf-8")
if "#define KGSL_GOVERNOR_CALL_INTERVAL 8000" not in kp:
    if "#define KGSL_GOVERNOR_CALL_INTERVAL 10000" not in kp:
        raise SystemExit("cannot find KGSL_GOVERNOR_CALL_INTERVAL in drivers/gpu/msm/kgsl_pwrscale.h")
    kp = kp.replace("#define KGSL_GOVERNOR_CALL_INTERVAL 10000", "#define KGSL_GOVERNOR_CALL_INTERVAL 8000", 1)
    kp_path.write_text(kp, encoding="utf-8")
print("[PASS] Adreno devfreq tuned for 60Hz PCHM30 (FLOOR=3500 CEILING=30000 INTERVAL=8000)", flush=True)
proof.append("adreno_devfreq_60hz=3500_30000_8000")

# 6. cpu-boost.c DRM wake boost + mutex/expiry hardening
cb_path = Path("drivers/cpufreq/cpu-boost.c")
cb_path.write_text(r'''/*
 * Copyright (c) 2013-2015,2017, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define pr_fmt(fmt) "cpu-boost: " fmt

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/sched.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/time.h>
#include <linux/mutex.h>
#ifdef CONFIG_DRM_MSM
#include <linux/msm_drm_notify.h>
#endif

struct cpu_sync {
	int cpu;
	unsigned int input_boost_min;
	unsigned int input_boost_freq;
};

static DEFINE_PER_CPU(struct cpu_sync, sync_info);
static struct workqueue_struct *cpu_boost_wq;

static struct work_struct input_boost_work;
static struct work_struct wake_boost_work;

static DEFINE_MUTEX(boost_lock);

static bool input_boost_enabled;

static unsigned int input_boost_ms = 40;
module_param(input_boost_ms, uint, 0644);

static unsigned int wake_boost_ms = 1000;
module_param(wake_boost_ms, uint, 0644);

static unsigned int sched_boost_on_input;
module_param(sched_boost_on_input, uint, 0644);

static bool sched_boost_active;
static bool screen_is_off;

static struct delayed_work input_boost_rem;
static unsigned long boost_expiry;
static u64 last_input_time;
static unsigned int min_input_interval = 40;
module_param(min_input_interval, uint, 0644);

static int set_input_boost_freq(const char *buf, const struct kernel_param *kp)
{
	int i, ntokens = 0, ret = 0;
	unsigned int val, cpu;
	const char *cp = buf;
	bool enabled = false;

	while ((cp = strpbrk(cp + 1, " :")))
		ntokens++;

	mutex_lock(&boost_lock);

	/* single number: apply to all CPUs */
	if (!ntokens) {
		if (sscanf(buf, "%u\n", &val) != 1) {
			ret = -EINVAL;
			goto out;
		}
		for_each_possible_cpu(i)
			per_cpu(sync_info, i).input_boost_freq = val;
		goto check_enable;
	}

	/* CPU:value pair */
	if (!(ntokens % 2)) {
		ret = -EINVAL;
		goto out;
	}

	cp = buf;
	for (i = 0; i < ntokens; i += 2) {
		if (sscanf(cp, "%u:%u", &cpu, &val) != 2) {
			ret = -EINVAL;
			goto out;
		}
		if (cpu >= num_possible_cpus()) {
			ret = -EINVAL;
			goto out;
		}

		per_cpu(sync_info, cpu).input_boost_freq = val;
		cp = strnchr(cp, PAGE_SIZE - (cp - buf), ' ');
		cp++;
	}

check_enable:
	for_each_possible_cpu(i) {
		if (per_cpu(sync_info, i).input_boost_freq) {
			enabled = true;
			break;
		}
	}
	input_boost_enabled = enabled;

out:
	mutex_unlock(&boost_lock);
	return ret;
}

static int get_input_boost_freq(char *buf, const struct kernel_param *kp)
{
	int cnt = 0, cpu;
	struct cpu_sync *s;

	for_each_possible_cpu(cpu) {
		s = &per_cpu(sync_info, cpu);
		cnt += snprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu, s->input_boost_freq);
	}
	cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static const struct kernel_param_ops param_ops_input_boost_freq = {
	.set = set_input_boost_freq,
	.get = get_input_boost_freq,
};
module_param_cb(input_boost_freq, &param_ops_input_boost_freq, NULL, 0644);

/*
 * The CPUFREQ_ADJUST notifier is used to override the current policy min to
 * make sure policy min >= boost_min. The cpufreq framework then does the job
 * of enforcing the new policy.
 */
static int boost_adjust_notify(struct notifier_block *nb, unsigned long val,
				void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int cpu = policy->cpu;
	struct cpu_sync *s = &per_cpu(sync_info, cpu);
	unsigned int ib_min = s->input_boost_min;

	switch (val) {
	case CPUFREQ_ADJUST:
		if (!ib_min)
			break;

		pr_debug("CPU%u policy min before boost: %u kHz\n",
			 cpu, policy->min);
		pr_debug("CPU%u boost min: %u kHz\n", cpu, ib_min);

		cpufreq_verify_within_limits(policy, ib_min, UINT_MAX);

		pr_debug("CPU%u policy min after boost: %u kHz\n",
			 cpu, policy->min);
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block boost_adjust_nb = {
	.notifier_call = boost_adjust_notify,
};

static void update_policy_online(void)
{
	unsigned int i;

	/* Re-evaluate policy to trigger adjust notifier for online CPUs */
	get_online_cpus();
	for_each_online_cpu(i) {
		pr_debug("Updating policy for CPU%d\n", i);
		cpufreq_update_policy(i);
	}
	put_online_cpus();
}

static void do_boost(unsigned int duration_ms)
{
	unsigned int i, ret;
	struct cpu_sync *i_sync_info;
	unsigned long new_expiry;

	mutex_lock(&boost_lock);

	if (!input_boost_enabled || screen_is_off) {
		mutex_unlock(&boost_lock);
		return;
	}

	new_expiry = jiffies + msecs_to_jiffies(duration_ms);
	if (time_after(new_expiry, boost_expiry))
		boost_expiry = new_expiry;

	/* Set the input_boost_min for all CPUs in the system */
	pr_debug("Setting boost min for all CPUs\n");
	for_each_possible_cpu(i) {
		i_sync_info = &per_cpu(sync_info, i);
		i_sync_info->input_boost_min = i_sync_info->input_boost_freq;
	}

	/* Update policies for all online CPUs */
	update_policy_online();

	/* Enable scheduler boost to migrate tasks to big cluster */
	if (sched_boost_on_input > 0 && !sched_boost_active) {
		ret = sched_set_boost(sched_boost_on_input);
		if (ret)
			pr_err("cpu-boost: sched boost enable failed\n");
		else
			sched_boost_active = true;
	}

	mod_delayed_work(cpu_boost_wq, &input_boost_rem,
			 time_after(boost_expiry, jiffies) ? (boost_expiry - jiffies) : 0);

	mutex_unlock(&boost_lock);
}

static void do_input_boost(struct work_struct *work)
{
	do_boost(input_boost_ms);
}

static void do_wake_boost(struct work_struct *work)
{
	do_boost(wake_boost_ms);
}

static void do_input_boost_rem(struct work_struct *work)
{
	unsigned int i, ret;
	struct cpu_sync *i_sync_info;

	mutex_lock(&boost_lock);

	/* If boost was extended, reschedule until expiry */
	if (time_after(boost_expiry, jiffies)) {
		mod_delayed_work(cpu_boost_wq, &input_boost_rem,
				 boost_expiry - jiffies);
		mutex_unlock(&boost_lock);
		return;
	}

	/* Reset the input_boost_min for all CPUs in the system */
	pr_debug("Resetting input boost min for all CPUs\n");
	for_each_possible_cpu(i) {
		i_sync_info = &per_cpu(sync_info, i);
		i_sync_info->input_boost_min = 0;
	}

	/* Update policies for all online CPUs */
	update_policy_online();

	if (sched_boost_active) {
		ret = sched_set_boost(0);
		if (ret)
			pr_err("cpu-boost: sched boost disable failed\n");
		sched_boost_active = false;
	}

	mutex_unlock(&boost_lock);
}

static void cpuboost_input_event(struct input_handle *handle,
		unsigned int type, unsigned int code, int value)
{
	u64 now;

	if (!input_boost_enabled || screen_is_off)
		return;

	now = ktime_to_us(ktime_get());
	if (now - last_input_time < (u64)min_input_interval * USEC_PER_MSEC)
		return;

	if (work_pending(&input_boost_work))
		return;

	queue_work(cpu_boost_wq, &input_boost_work);
	last_input_time = ktime_to_us(ktime_get());
}

static int cpuboost_input_connect(struct input_handler *handler,
		struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int error;

	handle = kzalloc(sizeof(struct input_handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "cpufreq";

	error = input_register_handle(handle);
	if (error)
		goto err2;

	error = input_open_device(handle);
	if (error)
		goto err1;

	return 0;
err1:
	input_unregister_handle(handle);
err2:
	kfree(handle);
	return error;
}

static void cpuboost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id cpuboost_ids[] = {
	/* multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y) },
	},
	/* touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) },
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler cpuboost_input_handler = {
	.event          = cpuboost_input_event,
	.connect        = cpuboost_input_connect,
	.disconnect     = cpuboost_input_disconnect,
	.name           = "cpu-boost",
	.id_table       = cpuboost_ids,
};

#ifdef CONFIG_DRM_MSM
static int cpuboost_drm_notifier_cb(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct msm_drm_notifier *evdata = data;
	int *blank;

	if (action != MSM_DRM_EARLY_EVENT_BLANK || !evdata || !evdata->data)
		return NOTIFY_OK;

	blank = evdata->data;

	if (*blank == MSM_DRM_BLANK_UNBLANK) {
		screen_is_off = false;
		if (wake_boost_ms > 0 && input_boost_enabled)
			queue_work(cpu_boost_wq, &wake_boost_work);
	} else if (*blank == MSM_DRM_BLANK_POWERDOWN) {
		screen_is_off = true;
		boost_expiry = jiffies;
		mod_delayed_work(cpu_boost_wq, &input_boost_rem, 0);
	}

	return NOTIFY_OK;
}

static struct notifier_block cpuboost_drm_nb = {
	.notifier_call = cpuboost_drm_notifier_cb,
	.priority = INT_MAX,
};
#endif

static int cpu_boost_init(void)
{
	int cpu, ret;
	struct cpu_sync *s;

	cpu_boost_wq = alloc_workqueue("cpuboost_wq", WQ_HIGHPRI, 0);
	if (!cpu_boost_wq)
		return -EFAULT;

	INIT_WORK(&input_boost_work, do_input_boost);
	INIT_WORK(&wake_boost_work, do_wake_boost);
	INIT_DELAYED_WORK(&input_boost_rem, do_input_boost_rem);

	for_each_possible_cpu(cpu) {
		s = &per_cpu(sync_info, cpu);
		s->cpu = cpu;
	}
	cpufreq_register_notifier(&boost_adjust_nb, CPUFREQ_POLICY_NOTIFIER);

	ret = input_register_handler(&cpuboost_input_handler);
	if (ret)
		pr_err("cpu-boost: failed to register input handler\n");

#ifdef CONFIG_DRM_MSM
	ret = msm_drm_register_client(&cpuboost_drm_nb);
	if (ret)
		pr_err("cpu-boost: failed to register msm_drm notifier\n");
#endif

	return 0;
}
late_initcall(cpu_boost_init);
''', encoding="utf-8")
print("[PASS] drivers/cpufreq/cpu-boost.c: upgraded with DRM wake boost + mutex/expiry hardening", flush=True)
proof.append("cpu_boost_drm_wake=applied")

Path(os.environ["NABU_PORT_PROOF"]).write_text("\n".join(proof) + "\n", encoding="utf-8")
PY

if [[ -n "${OUT_DIR:-}" && -f "$OUT_DIR/.config" && -x scripts/config ]]; then
  echo '===== Select 16ms PELT half-life (CONFIG_PELT_UTIL_HALFLIFE_16=y) ====='
  ./scripts/config --file "$OUT_DIR/.config" \
    -d PELT_UTIL_HALFLIFE_32 \
    -d PELT_UTIL_HALFLIFE_8 \
    -e PELT_UTIL_HALFLIFE_16
  grep -q '^CONFIG_PELT_UTIL_HALFLIFE_16=y$' "$OUT_DIR/.config"
  echo 'pelt_halflife=16ms' >> "$NABU_PORT_PROOF"
fi

cat "$NABU_PORT_PROOF"
echo '[PASS] Nabu Tier 1 + Tier 2 stability & responsiveness improvements staged'
