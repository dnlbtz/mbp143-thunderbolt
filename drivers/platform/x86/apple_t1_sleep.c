// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Daniel Betz <dnlbtz@gmail.com>
/*
 * apple_t1_sleep: tell the T1 of every S3 and wake, as macOS does, on the
 * MacBookPro14,3.
 *
 * The firmware's device for the T1, APP7777 (\_SB.PCI0.XHC1.RHUB.ASOC on
 * the MacBookPro14,3), has the method SOCW: SOCW(0) before S3 ("host
 * asleep"), SOCW(1) after the wake ("host awake"), both passed on to the
 * T1 through the EC. Linux calls neither. Without SOCW(1) the Touch Bar
 * stays dark after S3. Without SOCW(0), with the charger in, S3 cycles
 * after the first one often end by themselves 3 to 4 s after falling
 * asleep: 4 of 5 in a test with the Wi-Fi driver loaded, 0 of 15 with
 * SOCW sent.
 *
 * Ronald Tschalär's T1 iBridge driver (2019, revived by Aditya Garg in
 * 2023, not merged) calls SOCW in its suspend and resume; found only
 * shortly before this driver's first release.
 *
 * SOCW(0) is sent in prepare, before any device suspends, and SOCW(1) in
 * complete, after every device has resumed: the order in which it was
 * tested, and the one that keeps the T1's USB device awake around it.
 * Only for S3: s2idle and hibernation also run prepare and complete,
 * and whether the T1 wants SOCW there is not known.
 */

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/suspend.h>

#define SOCW_HOST_ASLEEP	0
#define SOCW_HOST_AWAKE		1

struct apple_t1_sleep {
	bool asleep;	/* SOCW(0) sent, SOCW(1) due */
};

static void apple_t1_socw(struct device *dev, u64 state)
{
	acpi_status status;

	status = acpi_execute_simple_method(ACPI_HANDLE(dev), "SOCW", state);
	if (ACPI_FAILURE(status))
		dev_warn(dev, "SOCW(%llu) failed: %s\n", state,
			 acpi_format_exception(status));
	else
		dev_dbg(dev, "SOCW(%llu)\n", state);
}

static int apple_t1_prepare(struct device *dev)
{
	struct apple_t1_sleep *t1 = dev_get_drvdata(dev);

	if (pm_suspend_target_state != PM_SUSPEND_MEM)
		return 0;
	apple_t1_socw(dev, SOCW_HOST_ASLEEP);
	t1->asleep = true;
	return 0;
}

static void apple_t1_complete(struct device *dev)
{
	struct apple_t1_sleep *t1 = dev_get_drvdata(dev);

	if (!t1->asleep)
		return;
	apple_t1_socw(dev, SOCW_HOST_AWAKE);
	t1->asleep = false;
}

static const struct dev_pm_ops apple_t1_pm_ops = {
	.prepare = pm_sleep_ptr(apple_t1_prepare),
	.complete = pm_sleep_ptr(apple_t1_complete),
};

/* Tested on this model only; the other T1 Macs have APP7777 too */
static const struct dmi_system_id apple_t1_tested[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Apple Inc."),
			DMI_MATCH(DMI_PRODUCT_NAME, "MacBookPro14,3"),
		},
	},
	{ }
};

static int apple_t1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_t1_sleep *t1;

	if (!dmi_check_system(apple_t1_tested))
		return -ENODEV;
	if (!acpi_has_method(ACPI_HANDLE(dev), "SOCW"))
		return -ENODEV;

	t1 = devm_kzalloc(dev, sizeof(*t1), GFP_KERNEL);
	if (!t1)
		return -ENOMEM;
	platform_set_drvdata(pdev, t1);
	return 0;
}

static const struct acpi_device_id apple_t1_ids[] = {
	{ "APP7777" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, apple_t1_ids);

static struct platform_driver apple_t1_driver = {
	.probe = apple_t1_probe,
	.driver = {
		.name = "apple_t1_sleep",
		.acpi_match_table = apple_t1_ids,
		.pm = pm_sleep_ptr(&apple_t1_pm_ops),
	},
};
module_platform_driver(apple_t1_driver);

MODULE_DESCRIPTION("Tell the T1 of every S3 and wake on the MacBookPro14,3, as macOS does");
MODULE_AUTHOR("Daniel Betz <dnlbtz@gmail.com>");
MODULE_LICENSE("GPL");
