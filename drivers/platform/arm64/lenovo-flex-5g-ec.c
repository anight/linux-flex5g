// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo Flex 5G: keyboard Fn lock, posture (laptop/tent/tablet) reporting
 * and the standby notification that puts out the keyboard backlight and LEDs.
 *
 * The embedded controller is protocol compatible with the one in the Yoga
 * C630, so this is a sub-driver of lenovo-yoga-c630. The register and command
 * values come from the ACPI tables (GIO0._L08 event handler, PEP0._DSM).
 */
#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/platform_data/lenovo-yoga-c630.h>
#include <linux/pm.h>

#include <drm/drm_panel.h>

/* 0: laptop, 1: tent/stand, 2: tablet */
#define FLEX5G_EC_REG_POSTURE		0x01

#define FLEX5G_EC_REG_KBD		0x1c
/* set: the top row sends the media keys, F1-F12 need Fn (power-on default) */
#define FLEX5G_EC_KBD_HOTKEYS		BIT(7)

/* LED register behind command 0x4e (read) / 0x4d (write), selected by 0x42 */
#define FLEX5G_EC_CMD_SELECT		0x42
#define FLEX5G_EC_CMD_LED_READ		0x4e
#define FLEX5G_EC_CMD_LED_WRITE		0x4d
#define FLEX5G_EC_LED_BANK		0x02
#define FLEX5G_EC_LED_REG		0xa0
#define FLEX5G_EC_LED_FN_LOCK		BIT(5)

/*
 * What ACPI does for the "display off" and "display on" functions of the
 * modern standby _DSM (PEP0._DSM, functions 3 and 4): set one bit in this
 * register. The EC switches the keyboard backlight and the LEDs it drives
 * off and on with them; nothing else tells it that the screen is dark or
 * that the machine sleeps.
 */
#define FLEX5G_EC_REG_STANDBY		0x0c
#define FLEX5G_EC_STANDBY_DISPLAY_OFF	BIT(0)
#define FLEX5G_EC_STANDBY_DISPLAY_ON	BIT(1)

struct flex5g_ec {
	struct yoga_c630_ec *ec;
	struct device *dev;
	struct input_dev *idev;
	struct notifier_block nb;
	struct drm_panel_follower follower;
	struct mutex lock;	/* serialises the Fn lock sequence */
	bool display_off;	/* what the EC was told last */
};

static int flex5g_ec_get_fn_lock(struct flex5g_ec *fec)
{
	int val = yoga_c630_ec_read8(fec->ec, FLEX5G_EC_REG_KBD);

	if (val < 0)
		return val;

	return !(val & FLEX5G_EC_KBD_HOTKEYS);
}

static int flex5g_ec_set_fn_lock(struct flex5g_ec *fec, bool on)
{
	u8 select[] = { FLEX5G_EC_CMD_SELECT, FLEX5G_EC_LED_BANK };
	u8 led_rd[] = { FLEX5G_EC_CMD_LED_READ, FLEX5G_EC_LED_REG };
	u8 led_wr[] = { FLEX5G_EC_CMD_LED_WRITE, FLEX5G_EC_LED_REG, 0 };
	u8 led;
	int val;
	int ret;

	guard(mutex)(&fec->lock);

	val = yoga_c630_ec_read8(fec->ec, FLEX5G_EC_REG_KBD);
	if (val < 0)
		return val;

	val &= ~FLEX5G_EC_KBD_HOTKEYS;
	if (!on)
		val |= FLEX5G_EC_KBD_HOTKEYS;

	ret = yoga_c630_ec_write8(fec->ec, FLEX5G_EC_REG_KBD, val);
	if (ret)
		return ret;

	/* the indicator follows the same sequence as the ACPI handler */
	ret = yoga_c630_ec_command(fec->ec, select, sizeof(select), NULL, 0);
	if (ret)
		return ret;

	ret = yoga_c630_ec_command(fec->ec, led_rd, sizeof(led_rd), &led, 1);
	if (ret)
		return ret;

	led &= ~FLEX5G_EC_LED_FN_LOCK;
	if (!on)
		led |= FLEX5G_EC_LED_FN_LOCK;
	led_wr[2] = led;

	ret = yoga_c630_ec_command(fec->ec, select, sizeof(select), NULL, 0);
	if (ret)
		return ret;

	return yoga_c630_ec_command(fec->ec, led_wr, sizeof(led_wr), NULL, 0);
}

static void flex5g_ec_report_posture(struct flex5g_ec *fec)
{
	int val = yoga_c630_ec_read8(fec->ec, FLEX5G_EC_REG_POSTURE);

	if (val < 0) {
		dev_err(fec->dev, "failed to read posture: %d\n", val);
		return;
	}

	dev_dbg(fec->dev, "posture %d\n", val);

	/* in tent and tablet posture the keyboard faces away from the user */
	input_report_switch(fec->idev, SW_TABLET_MODE, val != 0);
	input_sync(fec->idev);
}

static int flex5g_ec_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct flex5g_ec *fec = container_of(nb, struct flex5g_ec, nb);
	int ret;

	switch (event) {
	case LENOVO_EC_EVENT_POSTURE:
		flex5g_ec_report_posture(fec);
		break;
	case LENOVO_EC_EVENT_FN_LOCK:
		/* Fn+Esc: the EC only reports the key, the host does the switch */
		ret = flex5g_ec_get_fn_lock(fec);
		if (ret >= 0)
			ret = flex5g_ec_set_fn_lock(fec, !ret);
		if (ret < 0)
			dev_err(fec->dev, "failed to toggle Fn lock: %d\n", ret);
		else
			sysfs_notify(&fec->dev->kobj, NULL, "fn_lock");
		break;
	default:
		dev_dbg(fec->dev, "event %#lx\n", event);
		break;
	}

	return NOTIFY_OK;
}

static ssize_t fn_lock_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct flex5g_ec *fec = dev_get_drvdata(dev);
	int ret = flex5g_ec_get_fn_lock(fec);

	if (ret < 0)
		return ret;

	return sysfs_emit(buf, "%d\n", ret);
}

static ssize_t fn_lock_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct flex5g_ec *fec = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	ret = flex5g_ec_set_fn_lock(fec, on);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(fn_lock);

static struct attribute *flex5g_ec_attrs[] = {
	&dev_attr_fn_lock.attr,
	NULL
};
ATTRIBUTE_GROUPS(flex5g_ec);

static void flex5g_ec_standby(struct flex5g_ec *fec, u8 bit)
{
	int val;

	guard(mutex)(&fec->lock);

	val = yoga_c630_ec_read8(fec->ec, FLEX5G_EC_REG_STANDBY);
	if (val >= 0)
		val = yoga_c630_ec_write8(fec->ec, FLEX5G_EC_REG_STANDBY, val | bit);
	if (val < 0)
		dev_warn(fec->dev, "standby notification failed: %d\n", val);
	else
		fec->display_off = bit == FLEX5G_EC_STANDBY_DISPLAY_OFF;
}

/*
 * With a "panel" in the EC's device tree node the notification follows that
 * panel, as it follows the display under ACPI: off when the screen blanks,
 * which includes going to sleep, and on when it lights up again.
 */
static int flex5g_ec_panel_enabled(struct drm_panel_follower *follower)
{
	struct flex5g_ec *fec = container_of(follower, struct flex5g_ec, follower);

	flex5g_ec_standby(fec, FLEX5G_EC_STANDBY_DISPLAY_ON);

	return 0;
}

static int flex5g_ec_panel_disabling(struct drm_panel_follower *follower)
{
	struct flex5g_ec *fec = container_of(follower, struct flex5g_ec, follower);

	/*
	 * Not when the screen goes off because the machine shuts down or
	 * restarts. The EC keeps what it was told across a restart, and the
	 * firmware then shows its logo on a screen the EC holds dim.
	 */
	if (system_state >= SYSTEM_HALT && system_state <= SYSTEM_RESTART)
		return 0;

	flex5g_ec_standby(fec, FLEX5G_EC_STANDBY_DISPLAY_OFF);

	return 0;
}

static const struct drm_panel_follower_funcs flex5g_ec_follower_funcs = {
	.panel_enabled = flex5g_ec_panel_enabled,
	.panel_disabling = flex5g_ec_panel_disabling,
};

static void flex5g_ec_remove_follower(void *data)
{
	drm_panel_remove_follower(data);
}

static void flex5g_ec_unregister_notify(void *data)
{
	struct flex5g_ec *fec = data;

	yoga_c630_ec_unregister_notify(fec->ec, &fec->nb);
}

static int flex5g_ec_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	struct device *dev = &adev->dev;
	struct flex5g_ec *fec;
	int ret;

	fec = devm_kzalloc(dev, sizeof(*fec), GFP_KERNEL);
	if (!fec)
		return -ENOMEM;

	fec->ec = adev->dev.platform_data;
	fec->dev = dev;
	ret = devm_mutex_init(dev, &fec->lock);
	if (ret)
		return ret;
	dev_set_drvdata(dev, fec);

	fec->idev = devm_input_allocate_device(dev);
	if (!fec->idev)
		return -ENOMEM;

	fec->idev->name = "Lenovo Flex 5G EC";
	fec->idev->phys = "lenovo-flex-5g-ec/input0";
	fec->idev->id.bustype = BUS_I2C;
	input_set_capability(fec->idev, EV_SW, SW_TABLET_MODE);

	ret = input_register_device(fec->idev);
	if (ret)
		return ret;

	fec->nb.notifier_call = flex5g_ec_notify;
	ret = yoga_c630_ec_register_notify(fec->ec, &fec->nb);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, flex5g_ec_unregister_notify, fec);
	if (ret)
		return ret;

	flex5g_ec_report_posture(fec);

	/* the panel is named in the node of the EC itself, our parent */
	if (drm_is_panel_follower(dev->parent)) {
		fec->follower.funcs = &flex5g_ec_follower_funcs;
		ret = drm_panel_add_follower(dev->parent, &fec->follower);
		if (ret)
			return ret;

		ret = devm_add_action_or_reset(dev, flex5g_ec_remove_follower,
					       &fec->follower);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Without a panel to follow, system sleep is all there is to go by. Lights
 * left on are no reason to refuse to sleep or to wake: no error out.
 */
static int flex5g_ec_suspend(struct device *dev)
{
	struct flex5g_ec *fec = dev_get_drvdata(dev);

	if (!fec->follower.panel)
		flex5g_ec_standby(fec, FLEX5G_EC_STANDBY_DISPLAY_OFF);

	return 0;
}

static int flex5g_ec_resume(struct device *dev)
{
	struct flex5g_ec *fec = dev_get_drvdata(dev);

	if (!fec->follower.panel)
		flex5g_ec_standby(fec, FLEX5G_EC_STANDBY_DISPLAY_ON);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(flex5g_ec_pm_ops, flex5g_ec_suspend, flex5g_ec_resume);

/*
 * The screen may have been dark already when the shutdown or restart began
 * (blanked, or the lid closed): leave the EC in the state the firmware
 * expects to find it in.
 */
static void flex5g_ec_shutdown(struct auxiliary_device *adev)
{
	struct flex5g_ec *fec = dev_get_drvdata(&adev->dev);

	if (fec->display_off)
		flex5g_ec_standby(fec, FLEX5G_EC_STANDBY_DISPLAY_ON);
}

static const struct auxiliary_device_id flex5g_ec_id_table[] = {
	{ .name = YOGA_C630_MOD_NAME "." YOGA_C630_DEV_FLEX5G, },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, flex5g_ec_id_table);

static struct auxiliary_driver flex5g_ec_driver = {
	.name = YOGA_C630_DEV_FLEX5G,
	.id_table = flex5g_ec_id_table,
	.probe = flex5g_ec_probe,
	.shutdown = flex5g_ec_shutdown,
	.driver = {
		.dev_groups = flex5g_ec_groups,
		.pm = pm_sleep_ptr(&flex5g_ec_pm_ops),
	},
};
module_auxiliary_driver(flex5g_ec_driver);

MODULE_DESCRIPTION("Lenovo Flex 5G Fn lock, posture switch and standby notification");
MODULE_LICENSE("GPL");
