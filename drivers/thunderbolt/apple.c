// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - power off idle Alpine Ridge controllers on Macs
 *
 * Copyright (C) 2026 Daniel Betz <dnlbtz@gmail.com>
 *
 * On Macs with Alpine Ridge the firmware can cut a Thunderbolt controller's
 * power, in the branch it runs for macOS (and for Linux, which answers
 * _OSI("Darwin")). The root port's _PS3 cuts both power rails, Thunderbolt
 * and USB, when the NHI's and the xHCI's RTPC methods have been called with
 * 0 and the downstream ports of both have been put into D3 since. The
 * _PS0 methods of the upstream port, the NHI and the xHCI bring the power
 * back and wait for the links.
 *
 * Nothing in Linux calls RTPC, so the controller stays powered for good.
 * This lets the host router runtime suspend when nothing is connected to
 * it and, once the NHI and the xHCI are both runtime suspended and no USB
 * device is connected to the xHCI, clears both RTPC flags and takes the
 * two downstream ports through D3 again, the NHI's first: the last of them
 * keeps both rails on until the root port cuts them.
 *
 * The controller cannot signal a plug while it is off, and the xHCI's PME
 * does not reach the CPU on these machines. The firmware's hot plug GPE
 * does fire on every plug and unplug and sends Notify(NHI0, 0); its
 * handler sets RTPC back to 1, resumes the NHI (which powers the chain)
 * and holds the xHCI resumed for apple_hold_ms, so that a USB device has
 * time to connect. The same GPE also fires at three moments of the power
 * off; those notifies are ignored, any other one during it is a plug.
 *
 * The root port itself keeps its power, so the PCI core would take the
 * devices below it for D3hot and read their config space directly; a
 * read of a controller without power resets the machine. They are marked
 * D3cold before the cut, so that the PCI core resumes the chain first:
 * the upstream port's _PS0 brings the power back.
 *
 * The bridges of the chain are cut the way macOS cuts them: each one's
 * _PS3 is evaluated with the bridge in D0, without the D3hot that Linux's
 * PCI core writes first. After a cut in Linux's order a power-up within
 * about 2.5 s left the NHI's configuration wiped once the PCI core had
 * restored it; in macOS's order the controller can be powered up again at
 * once. The cut is the root port's runtime suspend, made here and
 * nowhere else: RTPC is set back to 1 right after it, so a later suspend
 * of the root port on its own does not cut again. A chain powered up
 * without the NHI (by a config space read) is taken down again here once
 * the upstream port is idle.
 *
 * Before hibernation and power off the controller is powered up again:
 * the firmware's _PTS(5) reads both controllers, and a read of one
 * without power resets the machine. Its _PTS(3) reads neither, and a
 * controller that is off stays off over a suspend to RAM: powering it
 * up just before made the EC end the sleep after 3 to 9 s when the
 * machine had been awake for more than about 80 minutes
 * (apple_bridge_prepare()). One that is on needs two things: SXFP(0)
 * before the host router sleeps, and the config space of the
 * controller's PCIe switch saved before the controller drops off the
 * bus (tb_apple_suspend_noirq(), apple_bridge_suspend_late()).
 */

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/pci.h>
#include <linux/platform_data/x86/apple.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/sched/signal.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "nhi.h"
#include "tb.h"

static int apple_rtd3 = -1;
module_param(apple_rtd3, int, 0444);
MODULE_PARM_DESC(apple_rtd3,
		 "power off idle Alpine Ridge controllers on Macs: 1 on every Mac whose firmware has RTPC, 0 never, -1 on the MacBookPro14,3 only (default: -1)");

static unsigned int apple_hold_ms = 5000;
module_param(apple_hold_ms, uint, 0644);
MODULE_PARM_DESC(apple_hold_ms,
		 "keep the xHCI resumed this long after a plug notify (ms, default: 5000)");

static unsigned int apple_ts3plus_ms = 500;
module_param(apple_ts3plus_ms, uint, 0644);
MODULE_PARM_DESC(apple_ts3plus_ms,
		 "approve a CalDigit TS3 Plus no sooner than this after it appeared, so that its card reader works (ms, 0: at once, default: 500)");

/*
 * A USB 2 only device in a port of a controller that is off: its USB 2
 * lines end at the chipset's xHCI, so it does not keep the controller on,
 * but after a suspend to RAM with the controller off the controller does
 * not come back until the next restart.
 */
enum {
	APPLE_USB2_NOTHING,	/* as 1.0.1: the controller is lost */
	APPLE_USB2_KEEP,	/* keep the controller on while one is in */
	APPLE_USB2_POWERUP,	/* power the controller up for the suspend */
	APPLE_USB2_RESET,	/* reset the ports after the wake, if all are off */
};

static int apple_usb2_suspend = APPLE_USB2_POWERUP;
module_param(apple_usb2_suspend, int, 0644);
MODULE_PARM_DESC(apple_usb2_suspend,
		 "a USB 2 device in a port, over a suspend to RAM: 0 nothing (its controller is lost), 1 keep the controller on while one is in, 2 power the controller up for the suspend, 3 reset the USB-C port controllers after the wake, or as 1 while the other side's controller is in use and on other Macs than the MacBookPro14,3 (default: 2)");

static unsigned int apple_wake_ms;
module_param(apple_wake_ms, uint, 0644);
MODULE_PARM_DESC(apple_wake_ms,
		 "power a controller that stayed off over a suspend to RAM up this long after the wake (ms, default: 0)");

/*
 * The MacBookPro14,3's pads, as its ACPI methods number them. A side's
 * two USB-C port controllers switch Alpine Ridge's 3.3 V, and one with a
 * device attached keeps it on, whatever the power requests say. So only
 * their reset, one line for all four, restarts a controller with a
 * device in its port. A power-up 1.5 s after the wake worked 7 of 7, the
 * reset's 1 s included.
 */
#define APPLE_PAD_PORT_RESET	0x0105000a	/* GPP_F10, active high */
#define APPLE_PAD_LOW_GPIO	0x1c03		/* mode, level and output */
#define APPLE_PAD_TX_OFF	0x0100
#define APPLE_RESET_MS		1000
#define APPLE_RESET_WAIT_MS	2000		/* the reset and 1 s more */

/* Thunderbolt and USB power requests of both controllers, GPP_H */
static const u32 apple_pad_requests[] = {
	0x01070004, 0x01070007, 0x01070005, 0x01070008,
};

#define APPLE_OFF_DELAY_MS	1000
/*
 * The power off causes plug notifies itself: one or two 47 to 103 ms
 * after its start, one 31 to 52 ms after the _PS3 of the NHI's port and
 * sometimes one 53 to 316 ms after the cut. For this long after each of
 * the three they are ignored, after the last two only the first: a plug
 * often brings two.
 */
#define APPLE_QUIET_MS		150
#define APPLE_CUT_QUIET_MS	500
/*
 * Any other notify during the power off and this long after it is taken
 * for a plug. Should the power off cause one at another moment, it must
 * not power the controller up again and again: after so many that brought
 * no USB device, the next ones are ignored until APPLE_EARLY_GAP_MS after
 * the last.
 */
#define APPLE_EARLY_MS		1000
#define APPLE_EARLY_MAX		3
#define APPLE_EARLY_GAP_MS	60000
/* Between the downstream ports' D3 and the cut, as on macOS */
#define APPLE_PRECUT_MS		500

/**
 * struct tb_apple - one Alpine Ridge controller on a Mac
 * @list: in apple_list
 * @nhi: the NHI
 * @nhi_pdev: the NHI's PCI device
 * @xhci: the xHCI of the same controller (a reference is held)
 * @pch_xhci: the chipset's xHCI, where the ports' USB 2 lines end (a
 *	      reference is held), or %NULL
 * @ups: the upstream port, whose _PS0 powers the controller up
 * @lock: serializes power off, power on and the hold
 * @off: the chain was taken down and its power cut
 * @repowered: something other than the NHI has powered the chain up
 *	       again since the cut (a config space read, say)
 * @usb2_only: only a USB 2 device in a port keeps the controller on
 * @removing: tb_apple_remove() has started, set under apple_list_lock
 * @held: the xHCI is held resumed after a notify
 * @sleeping: system sleep is in progress, no power off
 * @pm_held: the NHI and the xHCI are held resumed for the system sleep
 * @s3off: the controller stays off over this suspend to RAM
 * @notify: the notify handler is installed
 * @powering_off: the power off is in progress
 * @quiet_until: notifies are ignored until then (jiffies)
 * @quiet_left: so many of them
 * @early_until: a notify until then came right after a power off (jiffies)
 * @early_last: the last notify during or right after a power off that was
 *		taken for a plug (jiffies)
 * @early_count: how many of them brought no USB device
 * @cutting: the power off has RTPC at 0 and has not been ended by
 *	     something that needs the controller (apple_end_cut())
 * @wake_work: handles a plug notify
 * @resume_work: powers the controller up after a suspend to RAM
 * @release_work: ends the hold of the xHCI
 * @off_work: powers the controller off when idle
 * @pm_nb: system sleep notifier
 */
struct tb_apple {
	struct list_head list;
	struct tb_nhi *nhi;
	struct pci_dev *nhi_pdev;
	struct pci_dev *xhci;
	struct pci_dev *pch_xhci;
	struct pci_dev *ups;
	struct mutex lock;
	bool off;
	bool repowered;
	bool usb2_only;
	bool removing;
	bool held;
	bool sleeping;
	bool pm_held;
	bool s3off;
	bool notify;
	bool powering_off;
	unsigned long quiet_until;
	unsigned int quiet_left;
	unsigned long early_until;
	unsigned long early_last;
	unsigned int early_count;
	bool cutting;
	struct work_struct wake_work;
	struct delayed_work resume_work;
	struct delayed_work release_work;
	struct delayed_work off_work;
	struct notifier_block pm_nb;
};

static LIST_HEAD(apple_list);
static DEFINE_MUTEX(apple_list_lock);

/* The ports are reset after this suspend; the power-ups wait for it */
static bool apple_ports_reset;
/* Until the first controller's apple_pm_done() has started it */
static bool apple_ports_reset_due;

/*
 * The controller's state, if the driver powers it off. Callers use the
 * pointer after apple_list_lock is dropped. tb_apple_remove() frees the
 * state only with the NHI resumed and held, and the callers that
 * dereference it run only while the NHI or the bridges above it change
 * their runtime PM state: the NHI's runtime PM callbacks,
 * tb_apple_usb_busy() from the domain's runtime suspend, and the
 * bridges' callbacks through apple_find_bridge(). The root port's
 * prepare (apple_find_root()) runs with user space frozen, when no
 * driver is being removed; its runtime suspend finds the state the same
 * way, and is above the NHI too. Of those bridges the upstream port and the
 * NHI's downstream port are above the NHI, and the xHCI's downstream
 * port is above the xHCI, which tb_apple_remove() resumes too.
 * tb_apple_rtd3() only tests the pointer.
 */
static struct tb_apple *apple_find(struct tb_nhi *nhi)
{
	struct tb_apple *ap;

	guard(mutex)(&apple_list_lock);
	list_for_each_entry(ap, &apple_list, list)
		if (ap->nhi == nhi)
			return ap;
	return NULL;
}

/**
 * tb_apple_rtd3() - Is the controller powered off when idle
 * @nhi: the NHI
 *
 * Return: %true if this NHI is an Alpine Ridge on a Mac whose firmware
 * can power it off and the driver does.
 */
bool tb_apple_rtd3(struct tb_nhi *nhi)
{
	return apple_find(nhi);
}

static void apple_set_rtpc(struct tb_apple *ap, u64 val)
{
	acpi_handle h;
	acpi_status status;

	h = ACPI_HANDLE(&ap->nhi_pdev->dev);
	status = acpi_execute_simple_method(h, "RTPC", val);
	if (ACPI_FAILURE(status))
		pci_warn(ap->nhi_pdev, "RTPC(%llu) failed: %s\n", val,
			 acpi_format_exception(status));
	h = ACPI_HANDLE(&ap->xhci->dev);
	status = acpi_execute_simple_method(h, "RTPC", val);
	if (ACPI_FAILURE(status))
		pci_warn(ap->xhci, "RTPC(%llu) failed: %s\n", val,
			 acpi_format_exception(status));
}

static int apple_is_usb_device(struct device *dev, void *data)
{
	return dev->type && dev->type->name &&
	       !strcmp(dev->type->name, "usb_device");
}

static int apple_root_hub_busy(struct device *dev, void *data)
{
	if (!apple_is_usb_device(dev, NULL))
		return 0;
	/* A USB device below the root hub: something is connected */
	return device_for_each_child(dev, NULL, apple_is_usb_device);
}

/* No USB device is connected to either root hub of the xHCI */
static bool apple_xhci_empty(struct tb_apple *ap)
{
	return !device_for_each_child(&ap->xhci->dev, NULL, apple_root_hub_busy);
}

struct apple_usb2_find {
	const char *xhci;	/* the controller's xHCI in ACPI, "XHC2" */
	struct device *dev;
};

/*
 * A USB device on a port of the chipset's xHCI whose USB 3 companion is
 * on this controller's xHCI. The firmware names the companion in the
 * port's SSP package: { "XHC2", 4 } under \_SB.PCI0.XHC1.RHUB.HS05. A
 * USB device's ACPI companion is its port's.
 */
static int apple_usb2_port(struct device *dev, void *data)
{
	struct apple_usb2_find *f = data;
	struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER, NULL };
	acpi_handle h = ACPI_HANDLE(dev);
	union acpi_object *obj;
	int ret = 0;

	if (!apple_is_usb_device(dev, NULL) || !h ||
	    ACPI_FAILURE(acpi_evaluate_object(h, "SSP", NULL, &buf)))
		return 0;
	obj = buf.pointer;
	if (obj && obj->type == ACPI_TYPE_PACKAGE && obj->package.count &&
	    obj->package.elements[0].type == ACPI_TYPE_STRING &&
	    !strcmp(obj->package.elements[0].string.pointer, f->xhci)) {
		f->dev = dev;
		ret = 1;
	}
	kfree(buf.pointer);
	return ret;
}

static int apple_usb2_hub(struct device *dev, void *data)
{
	if (!apple_is_usb_device(dev, NULL))
		return 0;
	return device_for_each_child(dev, data, apple_usb2_port);
}

/* The USB 2 device in one of the controller's ports, or %NULL */
static struct device *apple_usb2_device(struct tb_apple *ap)
{
	struct acpi_device *adev = ACPI_COMPANION(&ap->xhci->dev);
	struct apple_usb2_find f = {};

	if (!ap->pch_xhci || !adev)
		return NULL;
	f.xhci = acpi_device_bid(adev);
	device_for_each_child(&ap->pch_xhci->dev, &f, apple_usb2_hub);
	return f.dev;
}

/*
 * Is another controller on for more than a USB 2 device? The ports cannot
 * be reset then. Called with apple_list_lock held.
 */
static bool apple_other_in_use(struct tb_apple *ap)
{
	struct tb_apple *other;

	list_for_each_entry(other, &apple_list, list)
		if (other != ap && !READ_ONCE(other->off) && !other->usb2_only)
			return true;
	return false;
}

/*
 * Does a USB 2 device keep the controller on? With @store the answer is
 * noted in the same step, so that two controllers with nothing but a
 * USB 2 device each do not keep one another on.
 */
static bool apple_usb2_keeps(struct tb_apple *ap, bool store)
{
	int mode = READ_ONCE(apple_usb2_suspend);
	bool keeps = (mode == APPLE_USB2_KEEP || mode == APPLE_USB2_RESET) &&
		     apple_usb2_device(ap);

	guard(mutex)(&apple_list_lock);
	if (keeps && mode == APPLE_USB2_RESET &&
	    dmi_match(DMI_PRODUCT_NAME, "MacBookPro14,3"))
		keeps = apple_other_in_use(ap);
	if (store)
		ap->usb2_only = keeps;
	return keeps;
}

/*
 * This controller is in use, or was just powered off: with
 * apple_usb2_suspend 3 one with a USB 2 device that is off has to go on
 * now, or the other way round. Its off_work decides.
 */
static void apple_check_others(struct tb_apple *ap)
{
	struct tb_apple *other;

	if (READ_ONCE(apple_usb2_suspend) != APPLE_USB2_RESET)
		return;
	guard(mutex)(&apple_list_lock);
	list_for_each_entry(other, &apple_list, list)
		if (other != ap && READ_ONCE(other->off) != ap->off)
			queue_delayed_work(system_dfl_wq, &other->off_work,
					   msecs_to_jiffies(APPLE_OFF_DELAY_MS));
}

/**
 * tb_apple_usb_busy() - Does a USB device keep the controller powered
 * @nhi: the NHI
 *
 * While one does, the NHI stays in D0: the firmware gives it no state
 * of its own on a powered controller (macOS cuts the Thunderbolt rail
 * instead), and after the NHI had been in D3hot with the controller
 * powered, the host router no longer answered after the next power-up
 * until a cold boot.
 */
bool tb_apple_usb_busy(struct tb_nhi *nhi)
{
	struct tb_apple *ap = apple_find(nhi);

	if (!ap)
		return false;
	if (!apple_xhci_empty(ap)) {
		scoped_guard(mutex, &apple_list_lock)
			ap->usb2_only = false;
		return true;
	}
	return apple_usb2_keeps(ap, true);
}

static int apple_pad_call(char *method, u32 pad, int val)
{
	union acpi_object args[2] = {
		{ .integer = { ACPI_TYPE_INTEGER, pad } },
		{ .integer = { ACPI_TYPE_INTEGER, val } },
	};
	struct acpi_object_list list = { val < 0 ? 1 : 2, args };

	return ACPI_FAILURE(acpi_evaluate_object(NULL, method, &list, NULL)) ?
		-EIO : 0;
}

static int apple_pad_drive(u32 pad, int val)
{
	return apple_pad_call("\\_SB.SGOV", pad, val) ?:
	       apple_pad_call("\\_SB.SGDO", pad, -1);
}

/* Is every other controller off, so that a reset of all ports is safe */
static bool apple_others_off(struct tb_apple *ap)
{
	struct tb_apple *other;

	guard(mutex)(&apple_list_lock);
	list_for_each_entry(other, &apple_list, list)
		if (other != ap && (!READ_ONCE(other->off) ||
				    READ_ONCE(other->repowered)))
			return false;
	return true;
}

/*
 * Restart the USB-C port controllers while the controllers are off.
 * Everything on the ports, the charger too, is gone for a moment.
 */
static void apple_ports_reset_work(struct work_struct *work)
{
	union acpi_object arg = {
		.integer = { ACPI_TYPE_INTEGER, APPLE_PAD_PORT_RESET }
	};
	struct acpi_object_list list = { 1, &arg };
	unsigned long long raw;
	int i;

	if (!apple_others_off(NULL)) {
		pr_warn("thunderbolt: a controller is on, USB-C ports not reset\n");
		return;
	}
	/* The SSD's power and reset are pads of the same group: make sure */
	if (ACPI_FAILURE(acpi_evaluate_integer(NULL, "\\_SB.GPC0", &list,
					       &raw)) ||
	    !raw || raw & APPLE_PAD_LOW_GPIO) {
		pr_warn("thunderbolt: unexpected reset pad, USB-C ports not reset\n");
		return;
	}
	/* The firmware has set the requests at the wake; _PS0 sets them again */
	for (i = 0; i < ARRAY_SIZE(apple_pad_requests); i++)
		if (apple_pad_drive(apple_pad_requests[i], 0))
			return;
	pr_info("thunderbolt: resetting the USB-C ports\n");
	if (!apple_pad_drive(APPLE_PAD_PORT_RESET, 1))
		msleep(APPLE_RESET_MS);
	apple_pad_call("\\_SB.SGOV", APPLE_PAD_PORT_RESET, 0);
	if (raw & APPLE_PAD_TX_OFF)
		apple_pad_call("\\_SB.SGDI", APPLE_PAD_PORT_RESET, -1);
}

static DECLARE_WORK(apple_ports_work, apple_ports_reset_work);

/*
 * Something needs the controller while it is being powered off. The _PS0
 * of the NHI and the xHCI and the _PS3 of their downstream ports set the
 * rails from the RTPC flags and from which of the two is in use: with the
 * flags at 0 and one of the two awake, the other one's rail is cut on its
 * own. An xHCI without its rail looks unplugged, and pciehp removes it.
 * So RTPC goes back to 1 before any of these methods runs.
 */
static void apple_end_cut(struct tb_apple *ap)
{
	if (xchg(&ap->cutting, false))
		apple_set_rtpc(ap, 1);
}

static void apple_quiet(struct tb_apple *ap, unsigned int ms,
			unsigned int count)
{
	WRITE_ONCE(ap->quiet_left, count);
	WRITE_ONCE(ap->quiet_until, jiffies + msecs_to_jiffies(ms));
}

/*
 * One step of the power off: release a port and wait until it has
 * suspended. Ends the power off if @child, the device below it, is awake
 * again; a port that is resumed itself ends it in
 * apple_bridge_runtime_resume().
 */
static void apple_port_down(struct tb_apple *ap, struct pci_dev *port,
			    struct pci_dev *child)
{
	int i;

	pm_runtime_put(&port->dev);
	for (i = 0; i < 100 && READ_ONCE(ap->cutting); i++) {
		if (pm_runtime_suspended(&port->dev))
			return;
		if (child && !pm_runtime_suspended(&child->dev)) {
			pci_dbg(child, "awake during the power off\n");
			break;
		}
		msleep(20);
	}
	if (i == 100)
		pci_warn(port, "did not suspend for the power off\n");
	apple_end_cut(ap);
}

/*
 * May every bridge of the chain suspend? Not with "on" in the power/control
 * of one, or with pcie_port_pm=off on the kernel command line: a power off
 * would wait for that bridge in vain, again and again. Allowed again, the
 * bridge suspends, and apple_bridge_suspended() schedules the power off.
 */
static bool apple_bridges_allowed(struct pci_dev *dsb0, struct pci_dev *dsb2,
				  struct pci_dev *ups, struct pci_dev *root)
{
	return dsb0->dev.power.runtime_auto && dsb2->dev.power.runtime_auto &&
	       ups->dev.power.runtime_auto && root->dev.power.runtime_auto;
}

static int apple_set_d3cold(struct pci_dev *pdev, void *data)
{
	/* What the PCI core does below a bridge it has put into D3cold */
	if (pm_runtime_suspended(&pdev->dev))
		pdev->current_state = PCI_D3cold;
	return 0;
}

static void apple_off_work(struct work_struct *work)
{
	struct tb_apple *ap = container_of(to_delayed_work(work),
					   struct tb_apple, off_work);
	struct pci_dev *dsb0 = pci_upstream_bridge(ap->nhi_pdev);
	struct pci_dev *dsb2 = pci_upstream_bridge(ap->xhci);
	struct pci_dev *root = pcie_find_root_port(ap->nhi_pdev);
	struct pci_dev *ups = ap->ups;

	guard(mutex)(&ap->lock);

	if (ap->held || ap->sleeping || READ_ONCE(ap->removing))
		return;
	/* Off: only apple_check_others() may want it on */
	if (ap->off && !READ_ONCE(ap->repowered)) {
		if (!apple_usb2_keeps(ap, false))
			return;
		pci_info(ap->nhi_pdev,
			 "USB 2 device in a port and the other controller in use, powering up\n");
		guard(mutex)(&apple_list_lock);
		if (!ap->removing)
			queue_work(system_dfl_wq, &ap->wake_work);
		return;
	}
	/* Cut again below what came up without the NHI */
	/*
	 * The NHI's runtime suspend schedules this again. While a USB
	 * device was connected the domain refused it, and only an unplug's
	 * notify makes the NHI try again; after a plug during a suspend to
	 * RAM the firmware does not report the unplug. So try here, once
	 * the xHCI has suspended.
	 */
	if (!pm_runtime_suspended(&ap->nhi_pdev->dev)) {
		if (pm_runtime_suspended(&ap->xhci->dev))
			pm_request_autosuspend(&ap->nhi_pdev->dev);
		apple_check_others(ap);
		return;
	}
	/* A plug or unplug schedules this again */
	if (!apple_xhci_empty(ap)) {
		pci_dbg(ap->nhi_pdev, "USB device connected, keeping power\n");
		return;
	}
	/*
	 * The NHI suspended before the device came up on the chipset's
	 * xHCI: resume it, the domain then refuses to suspend again.
	 */
	if (apple_usb2_keeps(ap, false)) {
		pci_info(ap->nhi_pdev, "USB 2 device %s in a port, keeping power\n",
			 dev_name(apple_usb2_device(ap) ?: &ap->xhci->dev));
		pm_request_resume(&ap->nhi_pdev->dev);
		return;
	}
	/* The suspend of the xHCI's downstream port schedules this again */
	if (!pm_runtime_suspended(&ap->xhci->dev))
		return;
	if (!dsb0 || !dsb2 || !ups || !root)
		return;
	if (!apple_bridges_allowed(dsb0, dsb2, ups, root)) {
		pci_dbg(ap->nhi_pdev, "a bridge above may not suspend, keeping power\n");
		return;
	}

	/*
	 * Both downstream ports go through D3 again with RTPC 0, the
	 * NHI's first: its _PS3 gives up the Thunderbolt rail, the xHCI
	 * port's _PS3 then finds both given up and keeps both rails on
	 * for the root port's _PS3, which cuts them. The root port is held
	 * until the upstream port has suspended and the chain below it is
	 * marked D3cold.
	 */
	apple_quiet(ap, APPLE_QUIET_MS, UINT_MAX);
	WRITE_ONCE(ap->powering_off, true);
	pm_runtime_get_sync(&dsb0->dev);
	pm_runtime_get_sync(&dsb2->dev);
	pm_runtime_get_noresume(&root->dev);
	/*
	 * The upstream port is held too, so that the downstream ports
	 * settle in D3 for APPLE_PRECUT_MS before the cut: macOS waits
	 * about 500 ms there.
	 */
	pm_runtime_get_noresume(&ups->dev);
	apple_set_rtpc(ap, 0);
	ap->off = true;
	WRITE_ONCE(ap->cutting, true);
	/* From before its _PS3, which apple_port_down() waits 2 s for */
	apple_quiet(ap, 2000 + APPLE_QUIET_MS, 1);
	apple_port_down(ap, dsb0, ap->nhi_pdev);
	WRITE_ONCE(ap->quiet_until,
		   jiffies + msecs_to_jiffies(APPLE_QUIET_MS));
	apple_port_down(ap, dsb2, ap->xhci);
	if (READ_ONCE(ap->cutting))
		msleep(APPLE_PRECUT_MS);
	apple_port_down(ap, ups, NULL);
	/*
	 * Nothing may end it from here on: RTPC 1 during the root port's
	 * _PS3 would switch the rails on again in the middle of it.
	 */
	if (pm_runtime_suspended(&ups->dev) && xchg(&ap->cutting, false)) {
		pci_walk_bus(root->subordinate, apple_set_d3cold, NULL);
		WRITE_ONCE(ap->repowered, false);
		pm_runtime_put_sync_suspend(&root->dev);
		/*
		 * RTPC 1 as soon as the rails are cut: the flags only matter
		 * at the root port's _PS3, and with them set a later suspend
		 * of the root port on its own (after a config space read
		 * powered the chain up, say) does not cut again unseen; the
		 * upstream port's suspend schedules a cut here instead.
		 */
		apple_set_rtpc(ap, 1);
		if (!pm_runtime_suspended(&root->dev)) {
			ap->off = false;
			WRITE_ONCE(ap->repowered, false);
			pci_warn(ap->nhi_pdev,
				 "root port did not suspend, keeping power\n");
			/* Its later suspend does not cut with RTPC 1: try again */
			mod_delayed_work(system_dfl_wq, &ap->off_work,
					 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
		}
	} else {
		apple_end_cut(ap);
		ap->off = false;
		WRITE_ONCE(ap->repowered, false);
		pci_info(ap->nhi_pdev, "in use again, not powering off\n");
		/* A config space read leaves the NHI suspended: try again */
		mod_delayed_work(system_dfl_wq, &ap->off_work,
				 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
		pm_runtime_put(&root->dev);
	}
	/* The GPE fires for the cut too, a little later */
	apple_quiet(ap, APPLE_CUT_QUIET_MS, 1);
	WRITE_ONCE(ap->early_until,
		   jiffies + msecs_to_jiffies(APPLE_EARLY_MS));
	WRITE_ONCE(ap->powering_off, false);
	if (ap->off) {
		pci_info(ap->nhi_pdev, "powering the controller off\n");
		apple_check_others(ap);
	}
}

/*
 * The bridges of the chain (the root port, the upstream port, the NHI's
 * and the xHCI's downstream ports) get a power domain of their own:
 * the PCI bus's power operations, but a runtime suspend in macOS's
 * order. macOS evaluates a bridge's _PS3 with the bridge in D0 and
 * writes its PMCSR only when it is armed for wake (IOPCIFamily
 * IOPCIDevice::setPCIPowerState); Linux's PCI core puts it into D3hot
 * first. Here the port driver suspends, the config space is saved, and
 * the PCI core is told the bridge is in D3hot already, so that
 * pci_set_power_state() skips the PMCSR write and only evaluates _PS3.
 * The resume is the PCI bus's own (_PS0, then the config restored).
 *
 * The upstream port's _PS0 powers the controller up whatever RTPC says.
 * When that happens without the NHI (a config space read below it), the
 * chain is marked repowered, and once the upstream port has suspended
 * again the power off runs once more: the root port's own _PS3 does not
 * cut with RTPC 1.
 */
static struct dev_pm_domain apple_bridge_pm_domain;

/* The controller whose upstream or downstream port this is */
static struct tb_apple *apple_find_bridge(struct pci_dev *pdev)
{
	struct tb_apple *ap;

	guard(mutex)(&apple_list_lock);
	list_for_each_entry(ap, &apple_list, list)
		if (ap->ups == pdev ||
		    pci_upstream_bridge(ap->xhci) == pdev ||
		    pci_upstream_bridge(ap->nhi_pdev) == pdev)
			return ap;
	return NULL;
}

/* The controller below this root port */
static struct tb_apple *apple_find_root(struct pci_dev *pdev)
{
	struct tb_apple *ap;

	guard(mutex)(&apple_list_lock);
	list_for_each_entry(ap, &apple_list, list)
		if (pcie_find_root_port(ap->nhi_pdev) == pdev)
			return ap;
	return NULL;
}

/*
 * PUPS under the root port is the firmware's note of the link to the
 * controller: 1 up, 0 put into L2 for a cut. When a controller stays off
 * over S3, the firmware powers it up itself at the wake, and the upstream
 * port's _PS0, finding the power on, leaves PUPS at 0. The next cut then
 * skips two steps: the link does not go into L2, and bit 26 of the plug
 * events register CS_20 is not set. A controller cut that way does not
 * survive a power-up within 1.5 s: it no longer answers until the next
 * cold start. PUPD(1) is the step _PS0 left out, and it sets PUPS.
 *
 * Called once the upstream port has resumed, which every power-up passes.
 */
static void apple_note_link_up(struct tb_apple *ap)
{
	union acpi_object args[2] = {
		{ .integer = { ACPI_TYPE_INTEGER, 1 } },
		{ .integer = { ACPI_TYPE_INTEGER, 2 } },	/* as _PS0 */
	};
	struct acpi_object_list list = { ARRAY_SIZE(args), args };
	acpi_handle h = ACPI_HANDLE(&pcie_find_root_port(ap->ups)->dev);
	unsigned long long up;
	acpi_status status;

	if (ACPI_FAILURE(acpi_evaluate_integer(h, "PUPS", NULL, &up)) || up)
		return;
	status = acpi_evaluate_object(h, "PUPD", &list, NULL);
	if (ACPI_FAILURE(status))
		pci_warn(ap->nhi_pdev, "PUPD(1) failed: %s\n",
			 acpi_format_exception(status));
	else
		pci_dbg(ap->nhi_pdev, "PUPS was 0 with the link up, set to 1\n");
}

static int apple_bridge_runtime_resume(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct tb_apple *ap = apple_find_bridge(pdev);
	int ret;

	/* Before the _PS0 of the device below, which comes next */
	if (ap && READ_ONCE(ap->cutting)) {
		pci_dbg(pdev, "resumed during the power off\n");
		apple_end_cut(ap);
	}

	/* Not through the NHI, which would have cleared ap->off */
	if (ap && ap->ups == pdev && READ_ONCE(ap->off)) {
		WRITE_ONCE(ap->repowered, true);
		pci_dbg(ap->nhi_pdev, "powered up without the NHI\n");
		/* User space is frozen, so only the kernel could do this */
		if (READ_ONCE(ap->s3off))
			pci_warn(ap->nhi_pdev,
				 "powered up on the way into the suspend\n");
	}
	ret = pci_bus_type.pm->runtime_resume(dev);
	if (!ret && ap && ap->ups == pdev)
		apple_note_link_up(ap);
	return ret;
}

/*
 * A bridge of the chain has suspended while the controller is on: the xHCI
 * or a bridge may have been held resumed until long after the NHI's suspend
 * (its power/control, set to "on" on AC by TLP, say), and the power off
 * waits for all of them. Not during a power off, which suspends them itself.
 * The upstream port with the controller off: power off again what came up
 * without the NHI.
 */
static void apple_bridge_suspended(struct pci_dev *pdev)
{
	struct tb_apple *ap = apple_find_bridge(pdev) ?: apple_find_root(pdev);

	if (!ap || READ_ONCE(ap->removing))
		return;
	if ((!READ_ONCE(ap->off) && !READ_ONCE(ap->powering_off)) ||
	    (pdev == ap->ups && READ_ONCE(ap->repowered)))
		mod_delayed_work(system_dfl_wq, &ap->off_work,
				 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
}

static int apple_bridge_runtime_suspend(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	const struct dev_pm_ops *pm = dev->driver ? dev->driver->pm : NULL;
	int ret;

	if (!dev->driver) {
		ret = pci_bus_type.pm->runtime_suspend(dev);
		if (!ret)
			apple_bridge_suspended(pdev);
		return ret;
	}
	if (pm && pm->runtime_suspend) {
		ret = pm->runtime_suspend(dev);
		if (ret)
			return ret;
	}
	pci_save_state(pdev);
	pdev->current_state = PCI_D3hot;
	ret = pci_set_power_state(pdev, PCI_D3cold);
	pci_dbg(pdev, "_PS3 without D3hot (%d), now %s\n", ret,
		pci_power_name(pdev->current_state));
	apple_bridge_suspended(pdev);
	return 0;
}

/* Called with ap->lock held */
static void apple_power_on_locked(struct tb_apple *ap)
{
	cancel_delayed_work(&ap->off_work);
	WRITE_ONCE(ap->repowered, false);
	/* Until the domain's next runtime suspend finds out */
	scoped_guard(mutex, &apple_list_lock)
		ap->usb2_only = false;
	if (ap->off) {
		apple_set_rtpc(ap, 1);
		ap->off = false;
		pci_info(ap->nhi_pdev, "powering the controller on\n");
	}
}

/* For a system sleep: power the controller up and keep it on */
static void apple_hold_on(struct tb_apple *ap)
{
	scoped_guard(mutex, &ap->lock)
		apple_power_on_locked(ap);
	if (!ap->pm_held) {
		pm_runtime_get_sync(&ap->nhi_pdev->dev);
		pm_runtime_get_sync(&ap->xhci->dev);
		ap->pm_held = true;
	}
}

static int apple_set_syscore(struct device *dev, void *data)
{
	bool *on = data;

	dev_pm_syscore_device(dev, *on);
	return device_for_each_child(dev, data, apple_set_syscore);
}

/*
 * Leave the controller off over a suspend to RAM. The PM core would
 * resume the chain: the PCI core wants every bridge in D0 for a system
 * sleep, the NHI's and the xHCI's drivers do not take part in smart
 * suspend, and the root hubs are resumed for their wakeup setting. With
 * the syscore flag set on the root port and all devices below it, the PM
 * core calls none of their callbacks, in no phase, so they stay runtime
 * suspended and in D3cold, with the config space saved at the cut.
 * direct_complete would do the same, but the root hubs' port devices are
 * never runtime suspended, which rules it out for all their parents.
 */
static bool apple_stay_off(struct tb_apple *ap, struct pci_dev *root)
{
	struct device *usb2;
	bool on = true;

	guard(mutex)(&ap->lock);
	/*
	 * Off, and not powered up again since by a config space read: a
	 * controller with power has to go through the whole suspend.
	 */
	if (!pm_suspend_via_firmware() || !ap->off ||
	    READ_ONCE(ap->repowered) || ap->held ||
	    !pm_runtime_suspended(&root->dev) ||
	    !pm_runtime_suspended(&ap->ups->dev) ||
	    !pm_runtime_suspended(&ap->nhi_pdev->dev) ||
	    !pm_runtime_suspended(&ap->xhci->dev))
		return false;
	/*
	 * A USB 2 device in a port: the controller would be lost. With
	 * apple_usb2_suspend 1, or 3 and the other controller in use, it is
	 * here only if one of the two was plugged in just now.
	 */
	switch (READ_ONCE(apple_usb2_suspend)) {
	case APPLE_USB2_KEEP:
	case APPLE_USB2_POWERUP:
		usb2 = apple_usb2_device(ap);
		if (usb2) {
			pci_info(ap->nhi_pdev,
				 "USB 2 device %s in a port, powering up for the suspend\n",
				 dev_name(usb2));
			return false;
		}
		break;
	case APPLE_USB2_RESET:
		usb2 = apple_usb2_device(ap);
		if (!usb2)
			break;
		if (!dmi_match(DMI_PRODUCT_NAME, "MacBookPro14,3") ||
		    !apple_others_off(ap)) {
			pci_info(ap->nhi_pdev,
				 "USB 2 device %s in a port and no reset possible, powering up for the suspend\n",
				 dev_name(usb2));
			return false;
		}
		pci_info(ap->nhi_pdev,
			 "USB 2 device %s in a port, resetting the ports after the wake\n",
			 dev_name(usb2));
		WRITE_ONCE(apple_ports_reset, true);
		WRITE_ONCE(apple_ports_reset_due, true);
		break;
	}
	apple_set_syscore(&root->dev, &on);
	WRITE_ONCE(ap->s3off, true);
	pci_info(ap->nhi_pdev, "staying off over the suspend\n");
	return true;
}

/*
 * The decision is made in the root port's prepare: user space is frozen
 * by then and can no longer power the controller up with a config space
 * read, and the devices below the root port have not been prepared yet.
 */
static int apple_bridge_prepare(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);

	if (pci_pcie_type(pdev) == PCI_EXP_TYPE_ROOT_PORT) {
		struct tb_apple *ap = apple_find_root(pdev);

		/* With pm_held it is on already, for a hibernation, say */
		if (ap && READ_ONCE(ap->sleeping) && !ap->pm_held) {
			if (apple_stay_off(ap, pdev))
				return 0;
			apple_hold_on(ap);
		}
	}
	return pci_bus_type.pm->prepare(dev);
}

/*
 * Suspend to RAM: the NHI's noirq suspend puts the link controllers to
 * sleep, and the controller drops off the bus with its PCIe switch,
 * before the PCI core saves the config space of the switch's ports in
 * their own noirq suspend. Saved then it reads all ones, and restored
 * on resume it gives them bus numbers ff and the devices below are
 * lost. Save it here, while the controller answers; the PCI core then
 * keeps it and leaves the port in D0. Not the root port, which keeps
 * its power. After Andrew Clunis's tb_ar_shim for the
 * MacBookPro14,1, https://github.com/orospakr/linux-apple-alpine-ridge-suspend
 */
static int apple_bridge_suspend_late(struct device *dev)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	int ret;

	ret = pci_bus_type.pm->suspend_late(dev);
	if (ret || !pm_suspend_via_firmware() ||
	    pci_pcie_type(pdev) == PCI_EXP_TYPE_ROOT_PORT)
		return ret;
	pci_save_state(pdev);
	pci_dbg(pdev, "config space saved before the controller sleeps\n");
	return 0;
}

static void apple_bridges_domain(struct tb_apple *ap, bool on)
{
	struct pci_dev *br[4] = {
		pci_upstream_bridge(ap->nhi_pdev),
		pci_upstream_bridge(ap->xhci),
		ap->ups,
		pcie_find_root_port(ap->nhi_pdev),
	};
	int i;

	if (!apple_bridge_pm_domain.ops.runtime_resume) {
		apple_bridge_pm_domain.ops = *pci_bus_type.pm;
		apple_bridge_pm_domain.ops.runtime_suspend =
			apple_bridge_runtime_suspend;
		apple_bridge_pm_domain.ops.runtime_resume =
			apple_bridge_runtime_resume;
		apple_bridge_pm_domain.ops.prepare = apple_bridge_prepare;
		apple_bridge_pm_domain.ops.suspend_late =
			apple_bridge_suspend_late;
	}
	for (i = 0; i < 4; i++) {
		if (!br[i])
			continue;
		if (on && !br[i]->dev.pm_domain)
			br[i]->dev.pm_domain = &apple_bridge_pm_domain;
		else if (!on && br[i]->dev.pm_domain == &apple_bridge_pm_domain)
			br[i]->dev.pm_domain = NULL;
	}
}

static void apple_release_work(struct work_struct *work)
{
	struct tb_apple *ap = container_of(to_delayed_work(work),
					   struct tb_apple, release_work);

	scoped_guard(mutex, &ap->lock) {
		if (!ap->held)
			return;
		/* It was a plug, see apple_early_notify() */
		if (!apple_xhci_empty(ap))
			WRITE_ONCE(ap->early_count, 0);
		pm_runtime_put(&ap->xhci->dev);
		ap->held = false;
		mod_delayed_work(system_dfl_wq, &ap->off_work,
				 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
	}
}

static void apple_resume_work(struct work_struct *work)
{
	struct tb_apple *ap = container_of(to_delayed_work(work),
					   struct tb_apple, resume_work);

	/* Not while the ports are still held in reset */
	flush_work(&apple_ports_work);
	queue_work(system_dfl_wq, &ap->wake_work);
}

static void apple_wake_work(struct work_struct *work)
{
	struct tb_apple *ap = container_of(work, struct tb_apple, wake_work);
	struct device *dev = &ap->nhi_pdev->dev;

	scoped_guard(mutex, &ap->lock) {
		/* apple_pm_done() queues this again after the resume */
		if (ap->s3off)
			return;
		apple_power_on_locked(ap);
	}

	/* Powers the chain up through the _PS0 methods */
	pm_runtime_get_sync(dev);

	scoped_guard(mutex, &ap->lock) {
		if (apple_hold_ms) {
			if (!ap->held) {
				pm_runtime_get(&ap->xhci->dev);
				ap->held = true;
			}
			mod_delayed_work(system_dfl_wq, &ap->release_work,
					 msecs_to_jiffies(apple_hold_ms));
		}
	}

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	pci_dbg(ap->nhi_pdev, "plug notify\n");
}

/*
 * A notify during or right after a power off, but not where the power off
 * causes its own: is it to be taken for a plug? Only the notify handler
 * calls this, and the handlers run one at a time.
 */
static bool apple_early_notify(struct tb_apple *ap)
{
	if (time_after(jiffies, ap->early_last +
				msecs_to_jiffies(APPLE_EARLY_GAP_MS)))
		WRITE_ONCE(ap->early_count, 0);
	if (READ_ONCE(ap->early_count) >= APPLE_EARLY_MAX)
		return false;
	ap->early_last = jiffies;
	WRITE_ONCE(ap->early_count, ap->early_count + 1);
	return true;
}

static void apple_notify(acpi_handle handle, u32 event, void *data)
{
	struct tb_apple *ap = data;

	if (event != ACPI_NOTIFY_BUS_CHECK && event != ACPI_NOTIFY_DEVICE_CHECK)
		return;
	if (time_before(jiffies, READ_ONCE(ap->quiet_until)) &&
	    READ_ONCE(ap->quiet_left)) {
		WRITE_ONCE(ap->quiet_left, ap->quiet_left - 1);
		pci_dbg(ap->nhi_pdev, "notify from the power off, ignored\n");
		return;
	}
	if (READ_ONCE(ap->powering_off) ||
	    time_before(jiffies, READ_ONCE(ap->early_until))) {
		if (!apple_early_notify(ap)) {
			pci_dbg(ap->nhi_pdev, "too many notifies during the power off, ignored\n");
			return;
		}
		pci_dbg(ap->nhi_pdev, "plug during the power off\n");
		apple_end_cut(ap);
	}
	queue_work(system_dfl_wq, &ap->wake_work);
}

/**
 * tb_apple_runtime_suspend() - The NHI has runtime suspended
 * @nhi: the NHI, after its domain has been suspended
 *
 * Schedules the power off, which waits for the xHCI to suspend too.
 *
 * Return: %0
 */
int tb_apple_runtime_suspend(struct tb_nhi *nhi)
{
	struct tb_apple *ap = apple_find(nhi);

	if (ap)
		mod_delayed_work(system_dfl_wq, &ap->off_work,
				 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
	return 0;
}

/**
 * tb_apple_runtime_resume() - The NHI is runtime resuming
 * @nhi: the NHI; the bridges above it have resumed, so the controller
 *	 is powered already
 *
 * Sets RTPC back to 1 if the controller was off.
 *
 * Return: %0
 */
int tb_apple_runtime_resume(struct tb_nhi *nhi)
{
	struct tb_apple *ap = apple_find(nhi);

	if (ap) {
		guard(mutex)(&ap->lock);
		apple_power_on_locked(ap);
	}
	return 0;
}

/**
 * tb_apple_quirk_ts3plus() - Let the CalDigit TS3 Plus start its USB first
 * @sw: the dock, just found
 *
 * The approval creates the PCIe tunnel, which starts the dock's USB
 * controllers. Started 0.41 to 0.47 s after the moment the dock appears
 * on a controller that is on, the USB 3 link between one of them and the
 * dock's card reader does not come up until the dock is plugged in again
 * (5 of 5 plugs, dock firmware 44.0); at up to 0.31 s and from 0.66 s on
 * it does (18 of 18). A dock approved at once starts them after about
 * 0.25 s, but after about 0.47 s when the plug had to power the
 * controller on, because the dock then appears 0.2 s later.
 */
void tb_apple_quirk_ts3plus(struct tb_switch *sw)
{
	unsigned int ms = READ_ONCE(apple_ts3plus_ms);

	if (ms && tb_apple_rtd3(sw->tb->nhi))
		sw->approve_at = (jiffies + msecs_to_jiffies(ms)) ?: 1;
}

/**
 * tb_apple_approve_wait() - Wait until a device may be approved
 * @sw: the device user space approves
 *
 * Called without tb->lock held.
 *
 * Return: %0, or the error to return to user space if a signal came.
 */
int tb_apple_approve_wait(struct tb_switch *sw)
{
	unsigned long at = sw->approve_at;
	unsigned long now = jiffies;

	if (!at || !time_after(at, now))
		return 0;
	tb_sw_dbg(sw, "approval waits %u ms\n", jiffies_to_msecs(at - now));
	return msleep_interruptible(jiffies_to_msecs(at - now)) ?
		restart_syscall() : 0;
}

/* Set by the firmware on a resume of the NHI (CTBT) */
#define APPLE_PLUG_EVENTS_CS_20		0x14
#define APPLE_PLUG_EVENTS_CS_20_BIT26	BIT(26)

/**
 * tb_apple_suspend_noirq() - Prepare the controller for suspend to RAM
 * @tb: the domain, with tb->lock held, before the host router suspends
 *
 * Without this the controller's upstream link does not come up again
 * after the resume when a device is connected. SXFP(0) under the NHI
 * ("Sx force power") drives both of the controller's power GPIOs low,
 * so that the controller keeps power in S3 only for what is connected.
 * If bit 26 of the plug events register CS_20 is set then, the
 * controller turns off and does not come back, so the bit is cleared
 * first, through the control channel, which is why this runs before
 * the domain suspends and not from the NHI's suspend_noirq. After
 * Francisco Beltrán Millalén's patch "thunderbolt: Call SXFP() on Apple
 * systems with Alpine Ridge when suspending" (v3, 2026-10-21).
 */
void tb_apple_suspend_noirq(struct tb *tb)
{
	struct tb_apple *ap = apple_find(tb->nhi);
	struct tb_switch *sw = tb->root_switch;
	unsigned int offset;
	acpi_handle handle;
	acpi_status status;
	u32 val;
	int ret;

	/* Suspend to RAM only, not to idle and not hibernation */
	if (!ap || !pm_suspend_in_progress() || !pm_suspend_via_firmware())
		return;
	handle = ACPI_HANDLE(&ap->nhi_pdev->dev);
	if (!acpi_has_method(handle, "SXFP"))
		return;

	offset = sw->cap_plug_events + APPLE_PLUG_EVENTS_CS_20;
	ret = tb_sw_read(sw, &val, TB_CFG_SWITCH, offset, 1);
	if (ret) {
		tb_sw_warn(sw, "CS_20 not readable (%d), no SXFP\n", ret);
		return;
	}
	tb_sw_dbg(sw, "CS_20 %#010x before SXFP\n", val);
	if (val & APPLE_PLUG_EVENTS_CS_20_BIT26) {
		val &= ~APPLE_PLUG_EVENTS_CS_20_BIT26;
		ret = tb_sw_write(sw, &val, TB_CFG_SWITCH, offset, 1);
		if (ret) {
			tb_sw_warn(sw, "CS_20 bit 26 not cleared (%d), no SXFP\n",
				   ret);
			return;
		}
	}

	status = acpi_execute_simple_method(handle, "SXFP", 0);
	if (ACPI_FAILURE(status))
		tb_sw_warn(sw, "SXFP(0) failed: %s\n",
			   acpi_format_exception(status));
	else
		tb_sw_dbg(sw, "SXFP(0) called\n");
}

static void apple_pm_done(struct tb_apple *ap)
{
	struct pci_dev *root = pcie_find_root_port(ap->nhi_pdev);
	unsigned int delay = READ_ONCE(apple_wake_ms);
	bool on = false;
	bool s3off;

	if (READ_ONCE(apple_ports_reset)) {
		delay = max(delay, APPLE_RESET_WAIT_MS);
		/* The ports' own plug notifies must not power it up early */
		apple_quiet(ap, delay, UINT_MAX);
		/* The notifiers are called one after the other */
		if (READ_ONCE(apple_ports_reset_due)) {
			WRITE_ONCE(apple_ports_reset_due, false);
			queue_work(system_dfl_wq, &apple_ports_work);
		}
	}
	scoped_guard(mutex, &ap->lock) {
		s3off = ap->s3off;
		if (s3off)
			apple_set_syscore(&root->dev, &on);
		WRITE_ONCE(ap->s3off, false);
		WRITE_ONCE(ap->sleeping, false);
	}
	if (s3off) {
		/*
		 * The firmware has powered the controller up at the wake, and
		 * something may have been plugged in meanwhile. Resume the
		 * chain as after a plug; the idle power off cuts it again.
		 */
		pci_dbg(ap->nhi_pdev, "back from the suspend\n");
		mod_delayed_work(system_dfl_wq, &ap->resume_work,
				 msecs_to_jiffies(delay));
		return;
	}
	if (ap->pm_held) {
		pm_runtime_put(&ap->xhci->dev);
		pm_runtime_mark_last_busy(&ap->nhi_pdev->dev);
		pm_runtime_put_autosuspend(&ap->nhi_pdev->dev);
		ap->pm_held = false;
	}
	/* For a power off that was due while sleeping was set */
	mod_delayed_work(system_dfl_wq, &ap->off_work,
			 msecs_to_jiffies(APPLE_OFF_DELAY_MS));
}

static int apple_pm_notify(struct notifier_block *nb, unsigned long action,
			   void *data)
{
	struct tb_apple *ap = container_of(nb, struct tb_apple, pm_nb);
	bool off;

	switch (action) {
	case PM_SUSPEND_PREPARE:
		/* Every controller's notifier runs before the first prepare */
		WRITE_ONCE(apple_ports_reset, false);
		scoped_guard(mutex, &ap->lock) {
			WRITE_ONCE(ap->sleeping, true);
			off = ap->off;
		}
		/* What is off is left to apple_bridge_prepare() */
		if (!off)
			apple_hold_on(ap);
		break;
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		scoped_guard(mutex, &ap->lock)
			WRITE_ONCE(ap->sleeping, true);
		apple_hold_on(ap);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		apple_pm_done(ap);
		break;
	}
	return NOTIFY_DONE;
}

/* The xHCI on the other downstream port of the NHI's upstream port */
static struct pci_dev *apple_find_xhci(struct pci_dev *nhi)
{
	struct pci_dev *ups, *pdev = NULL;
	struct pci_dev *dsb = pci_upstream_bridge(nhi);

	ups = dsb ? pci_upstream_bridge(dsb) : NULL;
	if (!ups)
		return NULL;

	for_each_pci_dev(pdev) {
		dsb = pci_upstream_bridge(pdev);
		if (pdev->class == PCI_CLASS_SERIAL_USB_XHCI && dsb &&
		    pci_upstream_bridge(dsb) == ups &&
		    acpi_has_method(ACPI_HANDLE(&pdev->dev), "RTPC"))
			return pdev;	/* with a reference */
	}
	return NULL;
}

/* The chipset's xHCI: on the root bus, not behind a root port */
static struct pci_dev *apple_find_pch_xhci(void)
{
	struct pci_dev *pdev = NULL;

	while ((pdev = pci_get_class(PCI_CLASS_SERIAL_USB_XHCI, pdev)))
		if (pci_is_root_bus(pdev->bus))
			return pdev;	/* with a reference */
	return NULL;
}

/**
 * tb_apple_probe() - Set up power off for an Alpine Ridge on a Mac
 * @nhi: the NHI, before nhi_probe()
 * @pdev: the NHI's PCI device
 *
 * Return: %true if the NHI is one whose controller the driver powers
 * off; the caller then gives it the runtime PM operations that call
 * tb_apple_runtime_suspend() and tb_apple_runtime_resume().
 */
bool tb_apple_probe(struct tb_nhi *nhi, struct pci_dev *pdev)
{
	struct tb_apple *ap;
	struct pci_dev *xhci;

	if (!apple_rtd3 || !x86_apple_machine)
		return false;
	if (apple_rtd3 < 0 && !dmi_match(DMI_PRODUCT_NAME, "MacBookPro14,3"))
		return false;
	switch (pdev->device) {
	case PCI_DEVICE_ID_INTEL_ALPINE_RIDGE_LP_NHI:
	case PCI_DEVICE_ID_INTEL_ALPINE_RIDGE_C_4C_NHI:
	case PCI_DEVICE_ID_INTEL_ALPINE_RIDGE_C_2C_NHI:
		break;
	default:
		return false;
	}
	if (!acpi_has_method(ACPI_HANDLE(&pdev->dev), "RTPC"))
		return false;
	xhci = apple_find_xhci(pdev);
	if (!xhci)
		return false;

	ap = kzalloc_obj(*ap);
	if (!ap) {
		pci_dev_put(xhci);
		return false;
	}
	ap->nhi = nhi;
	ap->nhi_pdev = pdev;
	ap->xhci = xhci;
	ap->pch_xhci = apple_find_pch_xhci();
	/* apple_find_xhci() found both */
	ap->ups = pci_upstream_bridge(pci_upstream_bridge(pdev));
	apple_bridges_domain(ap, true);
	mutex_init(&ap->lock);
	INIT_WORK(&ap->wake_work, apple_wake_work);
	INIT_DELAYED_WORK(&ap->resume_work, apple_resume_work);
	INIT_DELAYED_WORK(&ap->release_work, apple_release_work);
	INIT_DELAYED_WORK(&ap->off_work, apple_off_work);
	ap->pm_nb.notifier_call = apple_pm_notify;

	scoped_guard(mutex, &apple_list_lock)
		list_add_tail(&ap->list, &apple_list);
	register_pm_notifier(&ap->pm_nb);
	return true;
}

/**
 * tb_apple_start() - Start listening for plugs
 * @nhi: the NHI, after nhi_probe() succeeded
 */
void tb_apple_start(struct tb_nhi *nhi)
{
	struct tb_apple *ap = apple_find(nhi);
	acpi_status status;

	if (!ap)
		return;

	/*
	 * The power off takes the links of both downstream ports down:
	 * pciehp and acpiphp must not take that for an unplug.
	 */
	pci_ignore_hotplug(ap->nhi_pdev);
	pci_ignore_hotplug(ap->xhci);

	status = acpi_install_notify_handler(ACPI_HANDLE(&ap->nhi_pdev->dev),
					     ACPI_SYSTEM_NOTIFY, apple_notify,
					     ap);
	if (ACPI_FAILURE(status)) {
		pci_warn(ap->nhi_pdev, "no plug notify, keeping power: %s\n",
			 acpi_format_exception(status));
		/* Without the notify a plug would not power it on */
		tb_apple_remove(nhi);
		return;
	}
	ap->notify = true;
	pci_info(ap->nhi_pdev, "power off when idle, with %s\n",
		 pci_name(ap->xhci));
}

/**
 * tb_apple_remove() - Undo tb_apple_probe() and tb_apple_start()
 * @nhi: the NHI
 *
 * Leaves the controller powered.
 */
void tb_apple_remove(struct tb_nhi *nhi)
{
	struct tb_apple *ap = apple_find(nhi);
	struct pci_dev *xhci;

	if (!ap)
		return;

	/* Keeps the xHCI's downstream port, and its callbacks, resumed */
	xhci = ap->xhci;
	pm_runtime_get_sync(&xhci->dev);
	scoped_guard(mutex, &apple_list_lock)
		WRITE_ONCE(ap->removing, true);
	if (ap->notify)
		acpi_remove_notify_handler(ACPI_HANDLE(&ap->nhi_pdev->dev),
					   ACPI_SYSTEM_NOTIFY, apple_notify);
	flush_work(&apple_ports_work);
	cancel_delayed_work_sync(&ap->resume_work);
	cancel_work_sync(&ap->wake_work);
	cancel_delayed_work_sync(&ap->off_work);
	cancel_delayed_work_sync(&ap->release_work);

	scoped_guard(mutex, &ap->lock) {
		apple_power_on_locked(ap);
		if (ap->held) {
			pm_runtime_put(&ap->xhci->dev);
			ap->held = false;
		}
	}

	unregister_pm_notifier(&ap->pm_nb);
	if (ap->pm_held) {
		pm_runtime_put(&ap->xhci->dev);
		pm_runtime_put(&ap->nhi_pdev->dev);
	}
	scoped_guard(mutex, &apple_list_lock)
		list_del(&ap->list);
	apple_bridges_domain(ap, false);
	/* Queued by a bridge's suspend before it saw ap->removing */
	cancel_delayed_work_sync(&ap->off_work);
	pci_dev_put(ap->pch_xhci);
	kfree(ap);
	pm_runtime_put(&xhci->dev);
	pci_dev_put(xhci);
}
