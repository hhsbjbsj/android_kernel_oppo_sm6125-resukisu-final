// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A11x (PCHM30) PMI632 VIB_LDO Vibrator driver (/sys/class/leds/vibrator)
 * Exposes standard QTI/Android leds/vibrator sysfs (duration, activate, state, brightness)
 * so stock vendor.qti.hardware.vibrator.service works natively on mainline Linux 6.12.
 */

#include <linux/hrtimer.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define QPNP_VIB_LDO_REG_VSET_LB	0x40
#define QPNP_VIB_LDO_REG_EN_CTL		0x46
#define QPNP_VIB_LDO_EN			BIT(7)

#define QPNP_VIB_LDO_VMIN_MV		1504
#define QPNP_VIB_LDO_VMAX_MV		3544
#define QPNP_VIB_LDO_DEFAULT_MV		3000
#define QPNP_VIB_MAX_DURATION_MS	15000

struct pmi632_vib_ldo {
	struct device *dev;
	struct regmap *regmap;
	u32 base;
	u32 vmax_mv;
	struct led_classdev cdev;
	struct hrtimer timer;
	struct work_struct work;
	struct mutex lock;
	unsigned int duration_ms;
	bool active;
	bool state;
};

static int pmi632_vib_set_hw(struct pmi632_vib_ldo *vib, bool enable)
{
	int ret;

	if (enable) {
		__le16 vset = cpu_to_le16((u16)vib->vmax_mv);

		ret = regmap_bulk_write(vib->regmap,
					vib->base + QPNP_VIB_LDO_REG_VSET_LB,
					&vset, sizeof(vset));
		if (ret)
			return ret;
		return regmap_write(vib->regmap,
				    vib->base + QPNP_VIB_LDO_REG_EN_CTL,
				    QPNP_VIB_LDO_EN);
	}

	return regmap_write(vib->regmap,
			    vib->base + QPNP_VIB_LDO_REG_EN_CTL, 0);
}

static void pmi632_vib_work(struct work_struct *work)
{
	struct pmi632_vib_ldo *vib = container_of(work, struct pmi632_vib_ldo, work);

	mutex_lock(&vib->lock);
	pmi632_vib_set_hw(vib, vib->active);
	if (vib->active && vib->duration_ms > 0) {
		hrtimer_start(&vib->timer, ms_to_ktime(vib->duration_ms),
			      HRTIMER_MODE_REL);
	}
	mutex_unlock(&vib->lock);
}

static enum hrtimer_restart pmi632_vib_timer_fn(struct hrtimer *timer)
{
	struct pmi632_vib_ldo *vib = container_of(timer, struct pmi632_vib_ldo, timer);

	vib->active = false;
	schedule_work(&vib->work);
	return HRTIMER_NORESTART;
}

static void pmi632_vib_brightness_set(struct led_classdev *cdev,
				      enum led_brightness level)
{
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);

	mutex_lock(&vib->lock);
	hrtimer_cancel(&vib->timer);
	vib->active = (level != LED_OFF);
	if (vib->active && vib->duration_ms == 0)
		vib->duration_ms = 50;
	pmi632_vib_set_hw(vib, vib->active);
	if (vib->active)
		hrtimer_start(&vib->timer, ms_to_ktime(vib->duration_ms),
			      HRTIMER_MODE_REL);
	mutex_unlock(&vib->lock);
}

static ssize_t duration_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);

	return sysfs_emit(buf, "%u\n", vib->duration_ms);
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	if (val > QPNP_VIB_MAX_DURATION_MS)
		val = QPNP_VIB_MAX_DURATION_MS;

	mutex_lock(&vib->lock);
	vib->duration_ms = val;
	mutex_unlock(&vib->lock);
	return count;
}

static ssize_t activate_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);

	return sysfs_emit(buf, "%d\n", vib->active ? 1 : 0);
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&vib->lock);
	hrtimer_cancel(&vib->timer);
	if (val && vib->duration_ms > 0) {
		vib->active = true;
		pmi632_vib_set_hw(vib, true);
		hrtimer_start(&vib->timer, ms_to_ktime(vib->duration_ms),
			      HRTIMER_MODE_REL);
	} else {
		vib->active = false;
		pmi632_vib_set_hw(vib, false);
	}
	mutex_unlock(&vib->lock);
	return count;
}

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);

	return sysfs_emit(buf, "%d\n", vib->state ? 1 : 0);
}

static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct pmi632_vib_ldo *vib = container_of(cdev, struct pmi632_vib_ldo, cdev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&vib->lock);
	vib->state = !!val;
	if (!vib->state) {
		hrtimer_cancel(&vib->timer);
		vib->active = false;
		pmi632_vib_set_hw(vib, false);
	}
	mutex_unlock(&vib->lock);
	return count;
}

static DEVICE_ATTR_RW(duration);
static DEVICE_ATTR_RW(activate);
static DEVICE_ATTR_RW(state);

static struct attribute *pmi632_vib_attrs[] = {
	&dev_attr_duration.attr,
	&dev_attr_activate.attr,
	&dev_attr_state.attr,
	NULL,
};

static const struct attribute_group pmi632_vib_attr_group = {
	.attrs = pmi632_vib_attrs,
};

static const struct attribute_group *pmi632_vib_groups[] = {
	&pmi632_vib_attr_group,
	NULL,
};

static int pmi632_vib_probe(struct platform_device *pdev)
{
	struct pmi632_vib_ldo *vib;
	u32 uv = QPNP_VIB_LDO_DEFAULT_MV * 1000;
	int ret;

	vib = devm_kzalloc(&pdev->dev, sizeof(*vib), GFP_KERNEL);
	if (!vib)
		return -ENOMEM;

	vib->dev = &pdev->dev;
	vib->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!vib->regmap)
		return dev_err_probe(&pdev->dev, -ENODEV, "Failed to get parent regmap\n");

	ret = of_property_read_u32(pdev->dev.of_node, "reg", &vib->base);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Missing reg property\n");

	of_property_read_u32(pdev->dev.of_node, "qcom,vib-ldo-volt-uv", &uv);
	vib->vmax_mv = clamp_t(u32, uv / 1000, QPNP_VIB_LDO_VMIN_MV, QPNP_VIB_LDO_VMAX_MV);
	vib->duration_ms = 50;

	mutex_init(&vib->lock);
	INIT_WORK(&vib->work, pmi632_vib_work);
	hrtimer_init(&vib->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	vib->timer.function = pmi632_vib_timer_fn;

	/* Ensure motor is off on boot */
	pmi632_vib_set_hw(vib, false);

	vib->cdev.name = "vibrator";
	vib->cdev.max_brightness = 1;
	vib->cdev.brightness_set = pmi632_vib_brightness_set;
	vib->cdev.groups = pmi632_vib_groups;

	ret = devm_led_classdev_register(&pdev->dev, &vib->cdev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Failed to register vibrator led_classdev\n");

	platform_set_drvdata(pdev, vib);
	dev_info(&pdev->dev, "PMI632 VIB_LDO registered at 0x%x (%u mV) -> /sys/class/leds/vibrator\n",
		 vib->base, vib->vmax_mv);
	return 0;
}

static void pmi632_vib_remove(struct platform_device *pdev)
{
	struct pmi632_vib_ldo *vib = platform_get_drvdata(pdev);

	hrtimer_cancel(&vib->timer);
	cancel_work_sync(&vib->work);
	pmi632_vib_set_hw(vib, false);
}

static const struct of_device_id pmi632_vib_of_match[] = {
	{ .compatible = "oppo,pchm30-pmi632-vibrator" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmi632_vib_of_match);

static struct platform_driver pmi632_vib_driver = {
	.driver = {
		.name = "oppo-pchm30-pmi632-vibrator",
		.of_match_table = pmi632_vib_of_match,
	},
	.probe = pmi632_vib_probe,
	.remove = pmi632_vib_remove,
};
module_platform_driver(pmi632_vib_driver);

MODULE_DESCRIPTION("OPPO PCHM30 PMI632 VIB_LDO Vibrator Driver");
MODULE_LICENSE("GPL");
