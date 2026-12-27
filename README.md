# mbp143-thunderbolt

Thunderbolt power saving and a working suspend for the 15" MacBook Pro
of 2017 (MacBookPro14,3) on Linux, with packages for Arch/CachyOS and
for Ubuntu. The package has four kernel modules: a Thunderbolt driver
that switches idle Thunderbolt controllers off, `apple_t1_sleep`, which
tells the machine's T1 chip of every suspend to RAM (S3),
`apple_ec_wake`, which keeps S3 working after a wake by the lid, and
`apple_charger_port`, a hardware fault mitigation for a USB-C port, off
by default.

The machine has two Thunderbolt 3 controllers (Intel Alpine Ridge): one
for the two USB-C ports on the left, one for the two on the right. Each
controller has a Thunderbolt part and a USB controller of its own. Under
Linux both controllers stay powered all the time, also with nothing
plugged in, and draw about 1.5 W each. macOS switches a controller off
while nothing is plugged into its ports, and the machine's firmware can
do that for Linux too, but the kernel never asks it to.

This package replaces the kernel's `thunderbolt` driver with the same
driver plus these additions:

- It switches a controller off about 20 s after the last device has been
  unplugged from its two ports, and on again when something is plugged
  in. A USB 3 device plugged into a switched-off controller is ready
  about 1.5 s later, at 5 Gb/s.
- A USB 3 device plugged into a side with no other USB device on it
  comes up. With the kernel's own driver, that side's USB controller is
  runtime suspended by then (the kernel's default for this controller),
  and the signal with which a new device would wake it does not reach
  the processor on this machine. Tested on one MacBookPro14,3 with
  kernel 7.3.6: a USB stick and a USB Ethernet adapter, 12 plugs into
  the four ports, none there 10 s after the plug; with the USB
  controller then woken by hand, 11 came up (the stick in one port
  failed to enumerate). Not tried: waiting longer, USB 2 devices. With
  this driver the stick, plugged four times into a switched-off
  controller, was up about 1.5 s after each plug: the driver wakes the
  USB controller on every plug.
- Both controllers come back after S3. With the kernel's own driver both
  are gone after the resume, also with nothing plugged in, and resuming
  takes about 100 s longer. Tested on one MacBookPro14,3 with kernel
  7.3.7: four S3 cycles, with nothing plugged in and with a USB 3 stick
  on either side, both controllers and the stick back each time. Other
  parts of this machine still need work for S3 (see "Open").
- A controller comes back after S3 also with a USB 2 device (a mouse
  receiver, a Wi-Fi stick) in one of its ports. Such a device runs on
  the chipset's own USB controller, so the controller of its port is
  switched off while it is in, and with version 1.0.1 that controller
  was gone after the wake until the next restart. Now it is switched on
  just before S3; `apple_usb2_suspend` (see "The parameters") offers two
  other ways. Tested on one MacBookPro14,3 with kernel 7.3.7 and a USB 2
  Wi-Fi stick: 7 of 7 S3 cycles.
- Both controllers come back after a suspend to idle (s2idle). With
  version 1.0.1, and with the kernel's own driver, both are gone after
  the wake until the next restart, also with nothing plugged in. The fix
  is by Angel Lindo (@angellindo),
  https://github.com/angellindo/omarchy-pkgs/commit/b88f7ed6af. Tested
  on one MacBookPro14,3 with kernel 7.3.7: s2idle of 60, 120 and 300 s,
  with a USB 3 Ethernet adapter in and with nothing in.
- A controller that is switched off stays off during S3. Switching it on
  just before S3 made the machine wake by itself after 3 to 9 s if it
  had been awake for more than about 80 minutes. Tested on the same
  machine: after 95 minutes awake, an S3 of 8 h and one of 1 h, each up
  to the alarm set for it.
- The card reader of a CalDigit TS3 Plus dock works also when the dock
  is plugged into a switched-off controller. Approved as soon as it
  appears, the dock then loses its card reader until the next plug; the
  driver holds the approval back for half a second. It can be switched
  off (`apple_ts3plus_ms`, see "The parameters").
- It does all this on the MacBookPro14,3 only. On any other computer the
  driver behaves like the kernel's own.

The T1 chip runs the Touch Bar, Touch ID, the FaceTime camera and the
ambient light sensor. macOS tells it before every S3 that the machine
goes to sleep, and after the wake that it is awake again, through the
method `SOCW` of the firmware's T1 device (`APP7777`); Linux does
neither. `apple_t1_sleep` is a driver for that device and does it for
every S3, whichever way it is started:

- The Touch Bar comes back after S3. Without the module it stays dark.
- S3 with the charger in lasts until the machine is woken. Without the
  module, S3 cycles after the first one often end by themselves 3 to 4 s
  after falling asleep. Tested on one MacBookPro14,3 with kernel 7.3.7,
  the charger in and the Wi-Fi driver loaded, as on a normal system: 4
  of 5 S3 cycles ended early without the module, 0 of 15 with it.
- Not for s2idle or hibernation: whether the T1 wants it there is not
  known.
- It works only on the MacBookPro14,3, the one model it was tested on.
  The other Macs with a T1 have the same device.

Ronald Tschalär's driver for the T1 (2019, revived by Aditya Garg in
2023, not merged) sends the same two calls in its suspend and resume. It
was found only shortly before this release.

The embedded controller (EC), the chip that reports the lid to the
system, records what woke the machine. Once opening the lid has woken it
from S3, every later S3 ends by itself after 7 to 18 s until that
record is cleared; a power-off does not clear it. macOS clears it before
every sleep and after every wake, Linux does not. `apple_ec_wake` does
it for S3, s2idle and hibernation, on the MacBookPro14,3 only. Tested on
one with kernel 7.4.0, an alarm set 45 s ahead: after a wake by the lid
the next S3 ended after 7 s without the module and lasted until the
alarm with it.

Wi-Fi and sound on the same machine:
[mbp143-wifi](https://github.com/dnlbtz/mbp143-wifi),
[mbp143-audio](https://github.com/dnlbtz/mbp143-audio).

## Hardware fault mitigations

Some MacBooks have a hardware fault that others of the same model do not
have. For the faults below the package has a mitigation. Each is off by
default and only for a machine with that fault.

The package looks for these faults when it is installed or upgraded. If
it finds one, it prints a warning with the command that turns the
mitigation on. No warning does not prove that there is no fault. To look
again later:

    sudo /usr/lib/mbp143-thunderbolt/checkFaults

### A T1 that ends every S3

Every S3 ends by itself, after about 23 s the first time and about 43 s
from then on, and the T1 (`05ac:8600`) is gone from USB after the first.
The T1 does not answer the message the firmware sends it at every S3
entry, and the firmware then sets a clock alarm that wakes the machine.
Seen on one MacBookPro14,3 with its Touch Bar disconnected.

The check finds it only if the machine has slept since the last restart,
because the T1 is on USB until then.

With `hold_answer=1`, `apple_t1_sleep` holds the T1's answer line low
during S3, which the firmware takes for the answer. To turn it on, run
this and restart the computer:

    echo 'options apple_t1_sleep hold_answer=1' | sudo tee /etc/modprobe.d/apple_t1_sleep.conf

- It works for S3 only, and on the MacBookPro14,3 only.
- The T1 stays on during S3; the power it draws there is not known.

Tested on that machine with kernel 7.4.0: three S3 cycles of 60 s and
one of 240 s lasted until the alarm, and one of 41 minutes until a key
woke it. The T1 was on USB after each, and the camera worked.

### A USB-C port that ends S3 with a full battery

With the charger in one certain port and the battery full, S3 often ends
by itself after 10 to 15 s, and a machine that hibernates switches
itself on again after about 30 s; with the charger in another port both
last. In every sleep with a full battery the machine asks the charger
for a lower voltage. The USB-C controller of the faulty port restarts on
that request if the charger has been in it for more than about 78
minutes, and the charger's return wakes the machine. Seen on one port of
one MacBookPro14,3.

The check compares two counters the machine keeps for every port, the
attaches and the detaches: each restart adds an attach without a detach.
The faulty port had 310 more attaches than detaches, the good ones at
most one. The warning comes from 10 on.

Charging through another port avoids the fault. For the faulty port,
`apple_charger_port` has its controller restart just before the sleep,
which takes about 4 s, or about 5 s if it does not restart because the
charger was plugged in recently. To turn it on, run this with the number
of the port (several ports: `ports=1,3`) and restart the computer:

    echo 'options apple_charger_port ports=3' | sudo tee /etc/modprobe.d/apple_charger_port.conf

| `ports` | USB-C port |
|---|---|
| 1 | left rear |
| 2 | left near |
| 3 | right rear |
| 4 | right near |

Rear is at the display's hinge, near is closer to the user.

- Without `ports` the module does not load.
- It does nothing when the charger is in a port not named, when the
  battery is not full, for example with a charge limit of 60 %, or
  within 70 minutes of its last restart.
- It does nothing while a USB hub is connected. A dock or a monitor that
  charges the machine would lose its devices while they are in use.
- A battery that becomes full more than about 78 minutes into the sleep
  can probably still end it.
- It needs the kernel's `applesmc` driver, and works on the
  MacBookPro14,3 only.

Two MacBookPro14,3 were tested with kernel 7.4.0. On one, the right rear
port has the fault, both near ports do not, and the left rear port was
not tested; on the other, only the right rear port was tested, and it
does not have the fault. With the module, the battery full and the
charger in the faulty port, two S3 cycles of 40 and 90 s and two
hibernations lasted until the alarm; without it an S3 of 90 s ended
after 10 s.

## How it performs

The same MacBookPro14,3, idle, nothing plugged into the USB-C ports
except the charger, the power the machine takes from the charger as its
SMC reports it (key `PDTR`), four rounds with and without each:

| | saved |
|---|---|
| left controller off | 1.52 W |
| right controller off | 1.60 W |
| both | 3.1 W |

The charger keeps charging with the controller off: it does not need the
controller.

## Supported hardware

The MacBookPro14,3 only (15", 2017, Touch Bar):

    $ cat /sys/class/dmi/id/product_name
    MacBookPro14,3

Alpine Ridge is in all MacBook Pros of 2016 and 2017 (MacBookPro13,1 to
14,3), in the iMac of 2017 and in the iMac Pro (iMacPro1,1); from 2018
on Macs have its successor, Titan Ridge. The other Macs with Alpine
Ridge may offer the same switch in their firmware (the iMac Pro's has
the same methods), but the driver has only run on the MacBookPro14,3 and
leaves other Macs alone; see "Other Macs" below.

Tested with: the Arch package on two MacBookPro14,3 under CachyOS
(kernel 7.3.6), in daily use since 2026-12-01. Switch-ons of both
controllers, 21 of them 0 to 2 s after a switch-off; a USB 3 stick and a
USB Ethernet adapter plugged into each side while it was off; the driver
loaded a second time; hibernation with both controllers off; with kernel
7.3.7, S3 as above, and a Thunderbolt 3 dock (CalDigit TS3 Plus) with a
monitor on its second Thunderbolt port, plugged into a switched-off
controller: the dock's USB controllers, network port, card reader and
sound and the monitor came up, the controller switched off about 30 s
after the unplug, and the dock was back after S3. The same monitor on a
USB-C to HDMI adapter, plugged straight into a switched-off controller,
had its picture after 1.5 s. The Ubuntu package on a MacBookPro14,3
under Kubuntu 26.04 (kernel 7.0.0-43): both controllers taken, one
switched off 34 s after the install, the other kept on by a USB-C hub
plugged into its side. Its build, install and removal on Ubuntu 26.04
with kernels 7.0.0-30, 7.0.0-43 and 7.0.0-44. Version 1.1.0 with kernel
7.3.7: on one MacBookPro14,3 under CachyOS, two S3 cycles with a USB 2
Wi-Fi stick in and one s2idle, both controllers back each time; the
Ubuntu package installed over 1.0.1 on Ubuntu 26.04, both modules built
for 7.0.0-43 and 7.0.0-44, and removed. Version 1.2.0 with kernel 7.4.0
on one MacBookPro14,3 under CachyOS; its Ubuntu package is built but not
tested. Version 1.2.1 with kernel 7.4.0 on two MacBookPro14,3 under
CachyOS; the Ubuntu package installed and removed on Ubuntu 26.04, the
four modules built for 7.0.0-44.

## Install

Download the package from the
[releases](https://github.com/dnlbtz/mbp143-thunderbolt/releases) and
install it:

    sudo pacman -U mbp143-thunderbolt-dkms-*.pkg.tar.zst  # Arch/CachyOS
    sudo apt install ./mbp143-thunderbolt-dkms_*.deb      # Ubuntu 26.04

The install builds the driver for every installed kernel with DKMS; on
Ubuntu that takes the kernel's source package `linux-source`, which apt
installs with it. Then it reloads the Thunderbolt driver, so the new one
is in use at once; a restart is not needed. While a Thunderbolt device
or another computer is connected by Thunderbolt, it does not reload,
because a reload disconnects it, and says so; reload it yourself when
that suits you:

    sudo modprobe -r thunderbolt_net thunderbolt && sudo modprobe thunderbolt

## Uninstall

    sudo pacman -R mbp143-thunderbolt-dkms                # Arch/CachyOS
    sudo apt remove mbp143-thunderbolt-dkms               # Ubuntu 26.04

The kernel's own driver is reloaded the same way, and both controllers
stay powered as before.

## Check that it works

    $ cat /sys/module/thunderbolt/parameters/apple_rtd3
    -1
    $ journalctl -k -b -o cat | grep -E 'power off when idle|powering the controller'
    thunderbolt 0000:06:00.0: power off when idle, with 0000:07:00.0
    thunderbolt 0000:7c:00.0: power off when idle, with 0000:7d:00.0
    thunderbolt 0000:06:00.0: powering the controller off
    thunderbolt 0000:7c:00.0: powering the controller off

If the first command says "No such file", the kernel's own driver is
running: the install did not reload the driver (see "Install"), or DKMS
could not build the driver for this kernel (see "Kernel updates").
Without the "power off when idle" lines the machine is not a
MacBookPro14,3. Each plug into a switched-off controller adds a line
"powering the controller on", and "powering the controller off" about
20 s after the unplug.

    $ ls /sys/bus/platform/drivers/apple_t1_sleep/
    APP7777:00  bind  module  uevent  unbind

`APP7777:00` is the T1's device, taken by the driver. It logs nothing
while it works, only when a call fails. To see the calls at every S3,
`SOCW(0)` before it and `SOCW(1)` after the wake:

    echo 'module apple_t1_sleep +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
    journalctl -k -b -o cat | grep SOCW

    $ lsmod | grep -o apple_ec_wake
    apple_ec_wake

It logs nothing while it works, only when a write fails. To see what it
finds before and after every sleep (all zeros: nothing recorded):

    echo 'module apple_ec_wake +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
    journalctl -k -b -o cat | grep 'wake latch'

    $ cat /sys/module/apple_charger_port/parameters/ports
    3

The faulty ports it is set to; "No such file" without `ports`, because
the module is then not loaded. It logs nothing while it works, only when
the SMC does not answer. To see what it does before every sleep:

    echo 'module apple_charger_port +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
    journalctl -k -b -o cat | grep apple_charger_port

## Kernel updates

DKMS builds the driver again for every new kernel. The driver differs
between kernel series (7.0, 7.3, ...), so the package carries one patch
per series, for 7.0, 7.3 and 7.4 so far:

- A new kernel of a series the package has (7.3.7 after 7.3.6) gets the
  driver. On Arch/CachyOS the build checks that the new kernel's
  Thunderbolt interface (`include/linux/thunderbolt.h`) is still the one
  the package carries, and refuses the build if not; that kernel then
  runs with its own driver.
- On Ubuntu the driver is built from `linux-source`, which apt keeps at
  the newest kernel of a version: one source for all 7.0.0 kernels. An
  older kernel that is still installed and whose Thunderbolt interface
  differs from it (7.0.0-30) gets no build; the install says so in one
  line, and that kernel runs with its own driver:

      mbp143-thunderbolt-dkms: kernel 7.0.0-30-generic keeps its own
      Thunderbolt driver: its include/linux/thunderbolt.h differs from
      the one of linux-source-7.0.0 7.0.0-43.43, whose driver would not
      fit it

- A kernel of a new series (7.5) gets no build, with a line of the same
  kind, and runs with its own driver, controllers powered, until a
  release of this package adds the series.

A kernel without the Thunderbolt driver also gets no `apple_t1_sleep`,
no `apple_ec_wake` and no `apple_charger_port`. Nothing else changes in
any of these cases.

## What changes on the machine

- `/usr/src/mbp143-thunderbolt-<version>/` holds what DKMS builds from:
  the patches, the build script, and the mainline kernel's Thunderbolt
  driver sources for the series the package carries, which the build
  uses where the distribution has no kernel source package (Arch,
  CachyOS).
- DKMS puts the built driver at
  `/lib/modules/<kernel>/updates/dkms/thunderbolt.ko*`. The kernel's own
  `kernel/drivers/thunderbolt/thunderbolt.ko*` it moves to
  `/var/lib/dkms/mbp143-thunderbolt/original_module/<kernel>/<arch>/`
  and puts back when the package is removed; until then the package
  manager's check of the kernel package (`pacman -Qkk`, `dpkg --verify`)
  reports that file as missing. The initramfs is rebuilt with the new
  driver.
- `apple_t1_sleep.ko*` goes beside it. The kernel loads it at boot on
  every Mac with a T1, by the firmware's T1 device, and it takes that
  device on the MacBookPro14,3 only.
- `apple_ec_wake.ko*` and `apple_charger_port.ko*` go there too. The
  kernel loads them at boot on the MacBookPro14,3, by the model's name,
  `apple_charger_port` only if its parameter `ports` is set.
- `/usr/lib/mbp143-thunderbolt/reloadDriver` reloads the driver and
  loads or unloads the other three modules after an install, an upgrade
  or a removal (see "Install"). On Arch and CachyOS two pacman hooks in
  `/usr/share/libalpm/hooks` run it, after DKMS has built the driver and
  before DKMS removes it; on Ubuntu the package's own scripts do.
- `/usr/lib/mbp143-thunderbolt/checkFaults` warns after an install or an
  upgrade if the machine shows a hardware fault (see "Hardware fault
  mitigations"). It changes nothing.
- Nothing else: no service, no configuration file, no change to the
  kernel command line.

## The parts

| part | what it does |
|---|---|
| `drivers/thunderbolt/apple.c` | the power-off, S3 and the wait for the TS3 Plus, a new file of the kernel's Thunderbolt driver; the same for every kernel series |
| `drivers/platform/x86/apple_t1_sleep.c` | the driver that tells the T1 of every S3: it takes the firmware's T1 device `APP7777` and calls its `SOCW` with 0 before each S3 and 1 after the wake; the same for every kernel series |
| `drivers/platform/x86/apple_ec_wake.c` | the module that writes zeros to the EC's record of wake events (eight bytes from 0x6c) before and after every sleep; the same for every kernel series |
| `drivers/platform/x86/apple_charger_port.c` | the hardware fault mitigation for a USB-C port, off by default: restarts that port's USB-C controller before a sleep with a full battery, through the SMC keys `D<port>VC` and `AC-E`; the same for every kernel series |
| `patches/7.3.patch` | the hooks that call it, for kernel 7.3 (mainline 7.3.6, which CachyOS's 7.3.6-1 uses unchanged): `pci.c`, `quirks.c`, `switch.c`, `tb.c`, `tb.h`, `Makefile`; with a description at the top |
| `patches/7.4.patch` | the same hooks for kernel 7.4 (mainline 7.4) |
| `patches/7.0.patch` | the same hooks for kernel 7.0 (Ubuntu 26.04's 7.0.0-44): in `nhi.c` instead of `pci.c`, which 7.0 does not have |
| `dkms.conf`, `Kbuild`, `packaging/dkms/dkmsPrepare` | the DKMS build of the four modules: the kernel's own `drivers/thunderbolt`, `apple.c` added, the patch of the kernel's series applied; on Ubuntu from `linux-source`, elsewhere from the copy below. A kernel it does not fit (a series without a patch, another `thunderbolt.h`) is skipped with one line and keeps its own driver |
| `packaging/dkms/kernel/7.3.6`, `packaging/dkms/kernel/7.4.0` | mainline 7.3.6's and 7.4's `drivers/thunderbolt` and `include/linux/thunderbolt.h`, for distributions without a kernel source package; a kernel whose `thunderbolt.h` differs is refused |
| `packaging/dkms/vendorKernel` | adds such a copy for another kernel version, from kernel.org |
| `packaging/reloadDriver` | reloads the Thunderbolt driver after the package is installed, upgraded or removed, unless a Thunderbolt device is connected |
| `packaging/checkFaults` | warns when the machine shows a fault the package has a mitigation for |
| `packaging/arch/PKGBUILD`, `packaging/arch/*.hook` | the package for Arch and CachyOS; its pacman hooks run `reloadDriver` and `checkFaults` |
| `packaging/debian/buildDeb` | the package for Ubuntu and Kubuntu, built with `dpkg-deb`; it rebuilds the initramfs, which carries the `thunderbolt` driver there |

## How it works

The firmware's switch is in the SSDT `TbtPEG12`, one copy per
controller, in the branch the firmware runs for macOS (`OSDW`), which
Linux also gets because it answers `_OSI("Darwin")`. The `_PS3` of the
controller's PCIe root port cuts both power rails, Thunderbolt and USB,
when two flags are clear, one for the Thunderbolt part (NHI) and one for
the USB controller (xHCI); only the `RTPC` method of each sets its flag.
Condensed from the disassembled table, controller 1 (controller 2 is the
same with other GPIOs; `acpidump` and `iasl -d` give the whole of it):

```
Name (RTBT, One)    // Thunderbolt flag, set only by NHI0.RTPC
Name (RUSB, One)    // USB flag, set only by XHC2.RTPC

NHI0.RTPC (Arg0) { If (OSDW ()) { If (Arg0 <= One) { RTBT = Arg0 } } }
XHC2.RTPC (Arg0) { If (OSDW ()) { If (Arg0 <= One) { RUSB = Arg0 } } }

DSB0.PCDA ()      // _PS3 of the NHI's downstream port
    If (!RTBT) { <link down>; GNHI = Zero; UGIO () }
DSB2.PCDA ()      // _PS3 of the xHCI's downstream port
    If (!RUSB) { <link down>; GXCI = Zero; UGIO () }
PEG1.PCDA ()      // _PS3 of the root port
    If (!RTBT && !RUSB) {
        <link to L2>
        SGOV (0x01070004, Zero)    // Thunderbolt rail off
        SGOV (0x01070007, Zero)    // USB rail off
        GPCI = Zero; UGIO () }
PEG1.UGIO ()      // a rail stays on while its port or its flag says so
    Local0 = (GNHI || RTBT)
    Local1 = (GXCI || RUSB)
    If (GPCI && !Local0 && !Local1) { Local0 = One; Local1 = One }
    <rail on where Local0/Local1 is set, off where not>
```

So each downstream port gives up its rail in its own `_PS3`, and only
with its flag clear, and only the root port cuts both. The `_PS0`
methods of the ports (`PCEU`, and `PCED` of the upstream port, the NHI
and the xHCI) switch the rails on again, top down, and wait for the
links. macOS calls `RTPC` from its Thunderbolt and its xHCI driver;
nothing in Linux does.

- **When it switches off.** The host router (the controller as the
  Thunderbolt driver sees it) gets runtime PM, and routers connected to
  it do not, so the host router suspends only when nothing is connected.
  Its runtime suspend stops hot plug handling and nothing else: the link
  controller's sleep bit (`tb_lc_set_sleep`), which USB4 hosts set,
  takes an Alpine Ridge down at once, PCIe switch included, and the
  controller does not come back from that without a reboot. When the NHI
  and the xHCI are both runtime suspended and no USB device is connected
  to the xHCI, the driver calls `RTPC 0` on both and takes the NHI's
  downstream port through D3 again, then the xHCI's: `UGIO` keeps both
  rails on until the last of them. After 500 ms, as on macOS, the
  upstream port follows, then the driver suspends the root port itself,
  whose `_PS3` cuts both rails, and calls `RTPC 1` again at once; the
  rails stay off, and the root port can no longer cut them on its own
  later.
- **The bridges stay in D0 for the cut.** Linux's PCI core puts a port
  into D3hot before its `_PS3`; macOS evaluates `_PS3` with the port in
  D0 and leaves the port's own power state alone (IOPCIFamily,
  `IOPCIDevice::setPCIPowerState`). In Linux's order a switch-on within
  about 2.5 s of the cut leaves the NHI unusable: its configuration is
  wiped after the PCI core has restored it, and only powering the
  machine off clears that. So the four ports of the chain (the root
  port, the upstream port, the NHI's and the xHCI's downstream ports)
  get a PM domain whose runtime suspend saves their config space and
  evaluates `_PS3` without the D3hot write. Their resume is the PCI
  core's own. In this order the controller can be switched on again at
  once.
- **The devices below it are marked D3cold** before the cut. Otherwise
  the PCI core takes them for D3hot and reads their config space
  directly, and a read of a controller without power resets the machine.
  Marked D3cold, a read resumes the chain first.
- **A switch-on without the NHI.** The upstream port's `_PS0` switches
  the controller on whatever `RTPC` says, so a config space read below
  it brings the power back. When the upstream port suspends again after
  that, the driver cuts the power once more: with `RTPC 1` the root
  port's own `_PS3` does not.
- **When it switches on.** The controller cannot report a plug while it
  is off, and the xHCI's PME does not reach the CPU on this machine. The
  firmware's hot plug GPE (`_L55`, `_L56`) does fire on every plug and
  unplug and sends `Notify(NHI0, 0)`. The driver's handler calls `RTPC
  1`, resumes the NHI, which switches the chain on through the `_PS0`
  methods, and holds the xHCI resumed for `apple_hold_ms` so that a USB
  device has time to connect. The same hold makes a USB 3 device seen
  that is plugged in while the controller is on but its xHCI is
  suspended.
- **Its own notifies.** The switch-off fires the same GPE: at its
  start, about 40 ms after the `_PS3` of the NHI's port and sometimes
  up to 0.3 s after the cut. The handler ignores notifies for 150 ms
  after the first two moments and 500 ms after the cut, after the last
  two only the first;
  without that, the controller switched back on after every switch-off.
  Any other notify during the switch-off is a plug: the switch-off ends,
  or the controller switches on again right after the cut. Three such
  notifies in a row that bring no USB device, and the handler ignores
  them for a minute, so that it cannot keep the controller on.
- **Woken during the switch-off.** Something may need the controller
  while it is being switched off (a driver unload, a config space
  read). With `RTPC 0` and only one of the NHI and the xHCI awake, the
  firmware would cut the other one's rail alone. So the first resume of
  a port, or a device found awake again, sets `RTPC 1` and ends the
  switch-off; it is tried again once the controller is idle.
- **pciehp and acpiphp.** The NHI and the xHCI are marked
  `pci_ignore_hotplug()`, so the links going down are not taken for an
  unplug.
- **Hibernation, power off.** A sleep notifier switches the controller
  on and holds it before hibernation and restore; removing the driver
  (also at power off) switches it on. For a power off the firmware's
  `_PTS` reads both controllers, and a read of a controller without
  power resets the machine.
- **S3 with the controller off.** It stays off. Linux would switch it on
  to suspend its devices; so for this S3 the driver marks the root port
  and every device below it as `syscore` devices, whose suspend and
  resume callbacks the kernel does not call. It does so in the root
  port's `prepare`, when user space is frozen and can no longer switch
  the controller on with a config space read; one that has been switched
  on that way shortly before goes through the S3 described next. The
  firmware switches the controller on at the wake; the driver then
  resumes it as after a plug, so that a device plugged in meanwhile is
  seen, and switches it off again when it is idle. The firmware does not
  report the unplug of a USB device that was plugged in during the
  sleep; so the driver also starts the switch-off when the xHCI has
  suspended, which it does after every unplug.
- **S3 with the controller on.** The NHI's suspend puts the link
  controllers to sleep, and the controller drops off the bus with its
  PCIe switch before the PCI core saves the switch ports' config space.
  Saved then it would read all ones, and after the resume the ports
  would have bus numbers `ff` and lose the devices below them. So the
  switch ports save it a step earlier, in their `suspend_late`, after
  Andrew Clunis's (@orospakr) `tb_ar_shim` for the MacBookPro14,1,
  https://github.com/orospakr/linux-apple-alpine-ridge-suspend. And
  before the host router sleeps, the driver clears bit 26 of the plug
  events register `CS_20` and calls the firmware's `SXFP(0)` under the
  NHI, from Francisco Beltrán Millalén's patch "thunderbolt: Call SXFP()
  on Apple systems with Alpine Ridge when suspending" (v3): without it,
  he found, the controller's link stays down after the resume when a
  device is connected.
- **The CalDigit TS3 Plus.** Approving the dock starts its USB
  controllers. Started 0.41 to 0.47 s after the dock appears, the USB 3
  link between one of them and the dock's card reader does not come up
  until the next plug (5 of 5 plugs, dock firmware 44.0); up to 0.31 s
  and from 0.66 s on it does (18 of 18). These times are for a
  controller that is on, where an immediate approval starts them after
  about 0.25 s. A plug into a switched-off controller first has to power
  it up, the dock appears 0.2 s later, and an immediate approval falls
  into that gap. So the kernel's list of device quirks has an entry for
  this dock, and its approval waits until `apple_ts3plus_ms` after it
  appeared. Plugged into a switched-off controller, the dock's USB
  controllers and its network port are there 0.5 s later than without
  the wait (1.9 instead of 1.4 s after the plug); sound and a monitor on
  the dock are not delayed.

Earlier work: Lukas Wunner's series "Runtime PM for Thunderbolt on Macs"
(2017) switched off the Thunderbolt 1 and 2 controllers of older Macs
(Light Ridge to Falcon Ridge) through their firmware's `XRPE` and `TRPE`
and a wake GPE. Its PCI patches are in the kernel, its power-off part is
not, and it does not cover Alpine Ridge, whose firmware has `RTPC`
instead.

Andrew Clunis's `linux-apple-alpine-ridge-suspend` (2026, for the
MacBookPro14,1) found the fault in S3 and fixed it by saving the config
space of the controller's PCIe switch early, through a PM domain of its
own; this driver's fix for S3 follows it.

## The parameters

In `/sys/module/thunderbolt/parameters/`, set at boot with
`thunderbolt.<parameter>=<value>` on the kernel command line:

| parameter | default | what |
|---|---|---|
| `apple_rtd3` | `-1` | switch off idle Alpine Ridge controllers: `-1` on the MacBookPro14,3 only, `1` on every Mac whose firmware has `RTPC`, `0` never; read when the driver loads |
| `apple_hold_ms` | `5000` | how long the xHCI is held resumed after a plug, in milliseconds; writable |
| `apple_usb2_suspend` | `2` | a USB 2 device (a mouse receiver, a Wi-Fi stick) in a port of a switched-off controller, over S3: `0` nothing, the controller is gone until the next restart; `1` the controller stays on while the device is in, about 1.7 W; `2` the controller is switched on just before S3; `3` the USB-C port controllers are reset right after the wake and the controller is switched on 2 s later, on the MacBookPro14,3 and if the other controller goes into S3 switched off too, otherwise as `1`; writable |
| `apple_ts3plus_ms` | `500` | approve a CalDigit TS3 Plus no sooner than this after it appeared, in milliseconds; `0` approves it at once; writable, for the next plug |

## Other Macs

`thunderbolt.apple_rtd3=1` on the kernel command line switches the
driver on for every Mac with an Alpine Ridge controller whose firmware
has `RTPC`. It has not been tried on any. On the MacBookPro14,3 the
faults on the way to this driver were a controller dead until the
machine was powered off and a machine reset; another firmware may differ
in what the driver relies on. Watch the kernel log as under "Check that
it works", plug a USB device into each side while it is switched off,
and report what you saw in an issue at
https://github.com/dnlbtz/mbp143-thunderbolt/issues, with the model, the
kernel version and the kernel's Thunderbolt lines.

## Open

- **S3** with a Thunderbolt device was tried once, with the dock and on
  AC.
- **A plug in the 150 ms after the start of a switch-off** is ignored,
  together with the controller's own notifies: unplug and plug again.
- **What would not go upstream as it is.** Three things. The four PCIe
  ports of a controller get a PM domain of the driver's own while they
  are already bound to the PCIe port driver. The PCI core's record of a
  device's power state is set directly in two places. And the
  Thunderbolt driver also handles the controller's USB controller
  (xHCI), a device that belongs to the xHCI driver, `xhci-pci`. It does
  so only through interfaces any driver may use on another driver's
  device: it looks through the xHCI's child devices to see whether a USB
  device is connected, waits until the xHCI's own driver has suspended
  it, calls the xHCI's ACPI method `RTPC` itself, and after a plug holds
  the xHCI resumed with a runtime PM reference. So the package needs no
  change to `xhci-pci`, which matters because many kernels, CachyOS's
  among them, build `xhci-pci` into the kernel, where a package cannot
  replace it. Upstream, `xhci-pci` would call `RTPC` in its own runtime
  suspend and resume, as macOS's xHCI driver does.

## Troubleshooting

### A USB device plugged into a switched-off controller does not come up

Unplug it and plug it in again. A plug within 1 s after the controller
switched off is not seen (see "Open").

### Hibernation hangs or is aborted

Some setups for this machine remove the Thunderbolt controllers from PCI
in a hook before hibernation. That does not go with this driver: the
removal and a switch-on deadlocked in `acpiphp`. Remove that part of the
hook; with this driver hibernation works without it.

### tb-ar-shim is installed too

`tb_ar_shim` (package `tb-ar-shim-dkms`, from
https://github.com/orospakr/linux-apple-alpine-ridge-suspend) makes S3
work on these Macs with the kernel's own Thunderbolt driver. It puts a
PM domain of its own on the controller's PCIe upstream port, and so does
this driver; a device can have only one. With both installed, one of the
two loses the port, depending on which loads first, and its part fails:
S3, or switching the controller off. Not tried; it follows from both
modules' code. This driver does what `tb_ar_shim` does for S3, so remove
`tb_ar_shim`:

    sudo pacman -R tb-ar-shim-dkms                        # Arch/CachyOS, Omarchy
    sudo ./install.sh uninstall                           # elsewhere, in its repository

### Switch it off

Add `thunderbolt.apple_rtd3=0` to the kernel command line and restart
the machine. The driver then behaves like the kernel's own.

## Report a result

A report from any Mac with Alpine Ridge helps, the MacBookPro14,3
included, whether it worked or not. Open an issue at
https://github.com/dnlbtz/mbp143-thunderbolt/issues with:

    cat /sys/class/dmi/id/product_name
    uname -r
    journalctl -k -b | grep -e thunderbolt -e xhci_hcd

and what you plugged in, into which side, and what happened.

## Build from source

The Arch package, in `packaging/arch` (needs `git`):

    makepkg -f

The Ubuntu package (needs `dpkg-deb` and `git`):

    packaging/debian/buildDeb

For a new kernel series, the hooks for that series go into
`patches/<x.y>.patch`; `apple.c` stays as it is. On distributions
without a kernel source package the series' files are added with
`packaging/dkms/vendorKernel <x.y.z>`, which also checks that the patch
applies.

## Licence

GPL-2.0, see `LICENSE`, like the kernel driver it changes. The files
under `packaging/dkms/kernel/` are the Linux kernel's, unmodified.
