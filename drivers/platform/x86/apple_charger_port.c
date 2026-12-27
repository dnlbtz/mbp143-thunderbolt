// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Daniel Betz <dnlbtz@gmail.com>
/*
 * apple_charger_port: restart the USB-C controller of the charger's port
 * before a sleep with a full battery, on the MacBookPro14,3.
 *
 * A hardware fault mitigation, off by default: seen on one port of one
 * machine. Two others of its four ports do not have the fault (the last
 * one was not tested), nor does the same port of a second machine. The
 * parameter ports names the ports that have it, by the SMC's numbers;
 * without it the module does not load.
 *
 * About 6 s into S3 or a power-off, with the charger in and the battery
 * full, the SMC asks the charger for its low voltage, 5 V. If the charger
 * has been in a faulty port for more than about 78 min, that port's USB-C
 * controller restarts on the request: the charger drops out and returns,
 * and the SMC wakes the machine for it, or switches it on again after a
 * hibernation. For the next 78 min or so the same request restarts nothing.
 *
 * So this module has the SMC send the request while the machine is still
 * awake. The SMC key D<port>VC is the highest voltage in mV it takes from
 * the charger on a port, 0 for no limit; a write to AC-E makes it look at
 * the port again. With the limit at 5500 it asks for 5 V, the controller
 * restarts 3 to 3.6 s later, and the limit goes again. The charger is gone
 * for about half a second. The low voltage in the sleep stays.
 *
 * D<port>CA counts the attaches the SMC sees on a port; a restart adds one.
 *
 * Not while a USB hub is connected: a dock or a monitor that charges the
 * machine would lose its devices while they are still in use.
 *
 * The applesmc driver has no write for a key and exports nothing. This
 * module speaks the same protocol to the same I/O ports and holds
 * applesmc's own lock meanwhile; without applesmc it does nothing.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

#define SMC_DATA_PORT		0x300
#define SMC_CMD_PORT		0x304
#define SMC_CMD_READ		0x10
#define SMC_CMD_WRITE		0x11
#define SMC_ST_DATA		BIT(0)
#define SMC_ST_CLOSED		BIT(1)
#define SMC_ST_BUSY		BIT(2)

#define APPLE_PORTS		4
#define APPLE_BATTERY_FULL	BIT(5)	/* in B0FG */
#define APPLE_LOW_MV		5500	/* above the 5 V offer's upper limit */
#define APPLE_RESTART_MS	5000	/* seen: 3.0 to 3.6 s */
#define APPLE_RETURN_MS		5000
#define APPLE_POLL_MS		100
/* A controller that restarted less than this ago does not do it again */
#define APPLE_FRESH_S		(70 * 60)

static int apple_ports[APPLE_PORTS];
static int apple_nr_ports;
module_param_array_named(ports, apple_ports, int, &apple_nr_ports, 0444);
MODULE_PARM_DESC(ports,
	"USB-C ports whose controller restarts during a sleep: 1 left rear, 2 left near, 3 right rear, 4 right near (default: none, the module does not load)");

static unsigned long (*apple_lookup)(const char *name);

static DEFINE_MUTEX(apple_smc_gone_lock);
static bool apple_smc_gone;	/* applesmc is being unloaded */

/* The last restart this module saw */
static int apple_last_port;
static time64_t apple_last_time;

static int smc_wait(u8 val, u8 mask)
{
	int i, us = 8;

	for (i = 0; i < 24; i++) {
		if ((inb(SMC_CMD_PORT) & mask) == val)
			return 0;
		usleep_range(us, us * 2);
		if (i > 9)
			us <<= 1;
	}
	return -EIO;
}

static int smc_send_byte(u8 b)
{
	int err = smc_wait(0, SMC_ST_CLOSED);

	if (!err)
		err = smc_wait(SMC_ST_BUSY, SMC_ST_BUSY);
	if (!err)
		outb(b, SMC_DATA_PORT);
	return err;
}

static int smc_transfer(u8 cmd, const char *key, u8 *buf, u8 len)
{
	int i, err;

	err = smc_wait(0, SMC_ST_BUSY);
	if (!err)
		err = smc_wait(0, SMC_ST_CLOSED);
	if (err)
		return err;
	outb(cmd, SMC_CMD_PORT);
	for (i = 0; !err && i < 4; i++)
		err = smc_send_byte(key[i]);
	if (!err)
		err = smc_send_byte(len);
	for (i = 0; !err && i < len; i++) {
		if (cmd == SMC_CMD_WRITE) {
			err = smc_send_byte(buf[i]);
			continue;
		}
		err = smc_wait(SMC_ST_DATA | SMC_ST_BUSY,
			       SMC_ST_DATA | SMC_ST_BUSY);
		if (!err)
			buf[i] = inb(SMC_DATA_PORT);
	}
	return err ? err : smc_wait(0, SMC_ST_BUSY);
}

static int smc_key(u8 cmd, const char *key, u8 *buf, u8 len)
{
	struct mutex *lock;

	guard(mutex)(&apple_smc_gone_lock);
	if (apple_smc_gone)
		return -ENODEV;
	/* The first member of applesmc's struct applesmc_registers */
	lock = (struct mutex *)apple_lookup("applesmc:smcreg");
	if (!lock)
		return -ENODEV;
	guard(mutex)(lock);
	return smc_transfer(cmd, key, buf, len);
}

static int smc_read16(const char *key, u16 *val)
{
	u8 buf[2];
	int err = smc_key(SMC_CMD_READ, key, buf, sizeof(buf));

	if (!err)
		*val = get_unaligned_be16(buf);
	return err;
}

static int port_read(int port, const char *what, u16 *val)
{
	char key[5];

	snprintf(key, sizeof(key), "D%d%s", port, what);
	return smc_read16(key, val);
}

/* The highest voltage the SMC takes on a port, 0 for no limit */
static int port_limit(int port, u16 mv)
{
	char key[5];
	u8 buf[2], one = 1;
	int err;

	snprintf(key, sizeof(key), "D%dVC", port);
	put_unaligned_be16(mv, buf);
	err = smc_key(SMC_CMD_WRITE, key, buf, sizeof(buf));
	return err ? err : smc_key(SMC_CMD_WRITE, "AC-E", &one, 1);
}

static void port_no_limit(int port)
{
	int i, err;

	for (i = 0; i < 5; i++) {
		err = port_limit(port, 0);
		if (!err)
			return;
		msleep(APPLE_POLL_MS);
	}
	pr_err("port %d: voltage limit not taken back: %d; the charger stays at 5 V until it is plugged in again or the SMC is reset\n",
	       port, err);
}

/* The port with a charger above 5 V, 0 for none, < 0 for an error */
static int charger_port(void)
{
	int port, err;
	u16 mv;

	for (port = 1; port <= APPLE_PORTS; port++) {
		err = port_read(port, "VR", &mv);
		if (err)
			return err;
		if (mv > APPLE_LOW_MV)
			return port;
	}
	return 0;
}

static bool is_faulty_port(int port)
{
	int i;

	for (i = 0; i < apple_nr_ports; i++)
		if (apple_ports[i] == port)
			return true;
	return false;
}

static int is_external_hub(struct usb_device *udev, void *data)
{
	return udev->parent && udev->descriptor.bDeviceClass == USB_CLASS_HUB;
}

static void apple_restart_port(void)
{
	u16 flags, limit, before, now, mv;
	unsigned long start;
	bool restarted = false;
	int port, err;

	err = smc_read16("B0FG", &flags);
	if (err)
		goto err_read;
	if (!(flags & APPLE_BATTERY_FULL)) {
		pr_debug("battery not full\n");
		return;
	}
	port = charger_port();
	if (port <= 0) {
		err = port;
		if (err)
			goto err_read;
		pr_debug("no charger\n");
		return;
	}
	if (!is_faulty_port(port)) {
		pr_debug("port %d: left alone, not in ports\n", port);
		return;
	}
	if (port == apple_last_port &&
	    ktime_get_boottime_seconds() - apple_last_time < APPLE_FRESH_S) {
		pr_debug("port %d: restarted %lld s ago\n", port,
			 ktime_get_boottime_seconds() - apple_last_time);
		return;
	}
	if (usb_for_each_dev(NULL, is_external_hub)) {
		pr_debug("port %d: left alone, a USB hub is connected\n", port);
		return;
	}
	err = port_read(port, "VC", &limit);
	if (!err)
		err = port_read(port, "CA", &before);
	if (err)
		goto err_read;
	if (limit) {
		pr_debug("port %d: has a limit of %u mV already\n", port, limit);
		return;
	}

	start = jiffies;
	err = port_limit(port, APPLE_LOW_MV);
	while (!err && !restarted &&
	       time_before(jiffies, start + msecs_to_jiffies(APPLE_RESTART_MS))) {
		msleep(APPLE_POLL_MS);
		err = port_read(port, "CA", &now);
		restarted = !err && now != before;
	}
	pr_debug("port %d: %s after %u ms\n", port,
		 restarted ? "restarted" : "no restart",
		 jiffies_to_msecs(jiffies - start));
	if (err)
		pr_warn("port %d: no restart: %d\n", port, err);
	port_no_limit(port);
	if (restarted) {
		apple_last_port = port;
		apple_last_time = ktime_get_boottime_seconds();
	}

	/* Asleep only once the charger is back at its full voltage */
	start = jiffies;
	do {
		msleep(APPLE_POLL_MS);
		err = port_read(port, "VR", &mv);
	} while (!err && mv <= APPLE_LOW_MV &&
		 time_before(jiffies, start + msecs_to_jiffies(APPLE_RETURN_MS)));
	if (err)
		goto err_read;
	pr_debug("port %d: %u mV after %u ms\n", port, mv,
		 jiffies_to_msecs(jiffies - start));
	return;

err_read:
	if (err != -ENODEV)
		pr_warn("SMC not read: %d\n", err);
	else
		pr_debug("applesmc is not loaded\n");
}

static int apple_charger_pm_notify(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	if (action == PM_SUSPEND_PREPARE || action == PM_HIBERNATION_PREPARE)
		apple_restart_port();
	return NOTIFY_DONE;
}

/*
 * Before the Thunderbolt driver's notifier: the port's restart is a plug
 * event, for which it switches that side's controller on.
 */
static struct notifier_block apple_charger_pm_nb = {
	.notifier_call = apple_charger_pm_notify,
	.priority = 10,
};

/* applesmc's memory goes only after this has returned */
static int apple_smc_module_notify(struct notifier_block *nb,
				   unsigned long state, void *data)
{
	struct module *mod = data;

	if (strcmp(mod->name, "applesmc"))
		return NOTIFY_DONE;
	guard(mutex)(&apple_smc_gone_lock);
	if (state == MODULE_STATE_GOING)
		apple_smc_gone = true;
	else if (state == MODULE_STATE_COMING)
		apple_smc_gone = false;
	return NOTIFY_DONE;
}

static struct notifier_block apple_smc_module_nb = {
	.notifier_call = apple_smc_module_notify,
};

/* Read and tested on this model only */
static const struct dmi_system_id apple_charger_tested[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Apple Inc."),
			DMI_MATCH(DMI_PRODUCT_NAME, "MacBookPro14,3"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, apple_charger_tested);

static int __init apple_charger_port_init(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int i, err;

	if (!apple_nr_ports || !dmi_check_system(apple_charger_tested))
		return -ENODEV;
	for (i = 0; i < apple_nr_ports; i++) {
		if (apple_ports[i] < 1 || apple_ports[i] > APPLE_PORTS) {
			pr_err("ports: %d is not a port, 1 to %d are\n",
			       apple_ports[i], APPLE_PORTS);
			return -EINVAL;
		}
	}

	/* Not exported; a probe on it gives its address */
	err = register_kprobe(&kp);
	if (err)
		return err;
	apple_lookup = (void *)kp.addr;
	unregister_kprobe(&kp);

	err = register_module_notifier(&apple_smc_module_nb);
	if (err)
		return err;
	err = register_pm_notifier(&apple_charger_pm_nb);
	if (err)
		unregister_module_notifier(&apple_smc_module_nb);
	return err;
}
module_init(apple_charger_port_init);

static void __exit apple_charger_port_exit(void)
{
	unregister_pm_notifier(&apple_charger_pm_nb);
	unregister_module_notifier(&apple_smc_module_nb);
}
module_exit(apple_charger_port_exit);

MODULE_DESCRIPTION("MacBookPro14,3 hardware fault mitigation: restart a faulty USB-C port controller before a sleep with a full battery");
MODULE_AUTHOR("Daniel Betz <dnlbtz@gmail.com>");
MODULE_LICENSE("GPL");
