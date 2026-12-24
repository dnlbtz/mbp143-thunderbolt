// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Daniel Betz <dnlbtz@gmail.com>
/*
 * apple_ec_wake: clear the embedded controller's wake latch around every
 * suspend and hibernation, as macOS does, on the MacBookPro14,3.
 *
 * The embedded controller (EC) keeps a wake latch (EC 0x6c to 0x6f, LWE0
 * to LWE3 in the DSDT): one bit per wake event, set when that event wakes
 * the machine. While the bit of a lid wake is set, every S3 ends by itself
 * 7 to 18 s in, on the EC's lid event. The firmware's _WAK clears the
 * latch, but not for macOS, which does it itself, and so not for Linux,
 * which answers _OSI("Darwin"). A power-off does not clear it either.
 *
 * macOS's AppleACPIEC writes zeros to the latch and to the four bytes
 * after it when the system is about to sleep and again after the wake.
 * This module does the same.
 *
 * A PM notifier and a DMI match, not a driver with PM callbacks: the EC's
 * ACPI device belongs to the kernel's EC driver, and the firmware has no
 * other device for the latch. The notifier runs before any device
 * suspends, which is when macOS clears the latch too.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/types.h>

#define EC_WAKE_REASON		0x06	/* WKRS */
#define EC_WAKE_LATCH		0x6c	/* LWE0 to LWE3 */
#define EC_WAKE_LATCH_LEN	8	/* with the four bytes after it */

static void apple_ec_clear_latch(void)
{
	int i, err;

	for (i = 0; i < EC_WAKE_LATCH_LEN; i++) {
		err = ec_write(EC_WAKE_LATCH + i, 0);
		if (err) {
			pr_warn("wake latch byte %d not cleared: %d\n", i, err);
			return;
		}
	}
}

static void apple_ec_show_latch(const char *when)
{
	u8 latch[EC_WAKE_LATCH_LEN] = {};
	u8 reason = 0;
	int i;

	ec_read(EC_WAKE_REASON, &reason);
	for (i = 0; i < EC_WAKE_LATCH_LEN; i++)
		ec_read(EC_WAKE_LATCH + i, &latch[i]);
	pr_debug("%s: wake reason 0x%02x, wake latch %*phN\n", when, reason,
		 EC_WAKE_LATCH_LEN, latch);
}

static int apple_ec_pm_notify(struct notifier_block *nb, unsigned long action,
			      void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		apple_ec_show_latch("suspend");
		apple_ec_clear_latch();
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		apple_ec_show_latch("resume");
		apple_ec_clear_latch();
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block apple_ec_pm_nb = {
	.notifier_call = apple_ec_pm_notify,
};

/* Read and tested on this model only */
static const struct dmi_system_id apple_ec_tested[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Apple Inc."),
			DMI_MATCH(DMI_PRODUCT_NAME, "MacBookPro14,3"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, apple_ec_tested);

static int __init apple_ec_wake_init(void)
{
	if (!dmi_check_system(apple_ec_tested))
		return -ENODEV;
	return register_pm_notifier(&apple_ec_pm_nb);
}
module_init(apple_ec_wake_init);

static void __exit apple_ec_wake_exit(void)
{
	unregister_pm_notifier(&apple_ec_pm_nb);
}
module_exit(apple_ec_wake_exit);

MODULE_DESCRIPTION("Clear the EC's wake latch around every sleep on the MacBookPro14,3, as macOS does");
MODULE_AUTHOR("Daniel Betz <dnlbtz@gmail.com>");
MODULE_LICENSE("GPL");
