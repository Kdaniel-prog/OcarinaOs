# Driver model

Code: `kernel/device/device.c` (devices, buses, drivers, binding, power order), `kernel/power/device_power.c`
(`/sys/power`), `kernel/device/uevent.c`, `kernel/device/cpu.c`, `kernel/hal/bus/pci_bus.c`, the virtio bus in `kernel/hal/bus/virtio.c`, `kernel/drivers/usb/usb_bus.c`,
`kernel/hal/platform/acpi/acpi_bus.c`. sysfs itself is in [filesystems.md](../kernel/filesystems.md#sysfs).

The model follows Linux's `struct device` / `struct bus_type` / `struct device_driver` / `struct class` closely enough
that `/sys` reads the same as on Linux, which is what libdrm, libinput, udev and PipeWire walk.

## Objects
- **`device_t`**: name, parent, bus *or* class, `type_name` (DEVTYPE), the bus object (`bus_data`), driver data,
  optional device number. Embedded in the bus object (PCI function, USB device,
  interface, block device, network interface), so no extra allocation. Reference counted: `device_add` takes one for
  the tree, each child holds one on its parent, `release` frees the containing object.
- **`bus_type_t`**: `match` (returns the driver's ID entry), `uevent`, bus power callbacks, common attributes.
- **`device_driver_t`**: name, bus, ID table, `probe` (0 binds, `-ENODEV` lets the next driver try, any other `-errno` is
  logged as `[device] <name>: driver <driver> failed to attach (-N)` and the next driver tries), `remove`, `shutdown`,
  `power` (`suspend`/`resume`, the Linux `dev_pm_ops` subset in use). The state a driver needs later (suspend, resume,
  shutdown) goes in `device->driver_data`.
- **`device_class_t`**: `drm`, `net`, `block`, `sound`, `mem`, `input`, `video4linux`. A class device gets `/sys/class/<class>/<name>`,
  `subsystem` and `device` links, and with a device number `dev` plus `/sys/dev/{char,block}/M:m`. The class's
  `node_directory` (`dri`, `snd`, `input`) prefixes DEVNAME, as Linux's class `devnode` does.

Device numbers follow Linux's `devices.txt`: mem 1 (`null` 3, `zero` 5, `random` 8, `urandom` 9), input 13
(`eventN` = 64+N), sound 116 (control `card*32`, playback `+16+device`, capture `+24+device`, timer 33), DRM 226
(`card0` 0, `renderD128` 128), `sd` disks 8 (16 minors per disk), other disks and partitions 259 (dynamic).
CPUs are devices on the `cpu` bus below `/sys/devices/system/cpu` with `online`, `possible`, `present` and a
`topology/` directory per CPU built from the CPUID leaf 0xB shifts and the APIC IDs.

## Binding and hot-plug
`device_add` creates the sysfs directory and links, then offers a bus device to the bus's drivers in registration
order; `driver_register` offers a new driver every unbound device. Drivers register from the old init calls in
`kmain` (`virtio_gpu_init`, `ahci_initialize`, `network_drivers_probe_all`, …), so the boot order is unchanged.
`device_remove` (hot-unplug) removes children newest first, unbinds the driver (`remove`), deletes the sysfs entries
(open attribute files then read `ENODEV`) and drops the tree's reference. A sleeping, recursive **hot-plug lock**
serializes add, remove, binding and power transitions; probes may add child devices. Lock order: hot-plug lock before
the block bounce lock.

`device_probing()` is the device whose probe runs on this thread: class devices registered from a probe (network
interfaces, disks) hang below it, as Linux drivers pass `&pdev->dev` as the parent.

## Buses
| Bus | Devices | Matching |
|-----|---------|----------|
| `pci` | every enumerated function, below `pci0000:<bus>` or its bridge | `pci_device_id_t`: vendor, device (`PCI_ANY_ID`), masked class |
| `virtio` | `virtioN` added by the `virtio-pci` driver below each virtio PCI function it serves | virtio device ID (net 1, block 2, GPU 16, sound 25) |
| `usb` | `<bus>-<ports>` devices below `usbN` (the xHCI root hub), `<device>:<configuration>.<interface>` interfaces | interface class; the four class drivers keep their `probe(usb_device, interface)` |
| `acpi` | namespace devices with a `_HID`, thermal zones (`LNXTHERM`) and display outputs with `_BCL` and `_BCM` (`LNXVIDEO`), below `LNXSYSTM:00`, named `<HID>:<instance>` | `_HID` strings; drivers `battery` (`PNP0C0A`), `ac` (`ACPI0003`), `thermal` (`LNXTHERM`), `video` (`LNXVIDEO`) |

The `virtio-pci` driver only claims the device types OcarinaOs drives itself, so virtio-rng stays free for the
Linux driver shim. The ATA PIO driver probes the legacy ISA ports and has no bus device; its disks sit under
`/sys/devices/virtual/block`.

## Uevents
Every device with a bus or a class sends Linux's uevent: `add` once its sysfs entries exist, `bind`/`unbind` around
the driver, `remove` before its entries go. The message is `action@devpath` then `ACTION`, `DEVPATH`, `SUBSYSTEM`,
`DEVTYPE`, `DRIVER`, the bus/class variables (`PCI_ID`, `MODALIAS`, `PRODUCT`, `INTERFACE`, `PARTN`, …), `MAJOR`,
`MINOR`, `DEVNAME` and `SEQNUM`, NUL-separated, broadcast to `NETLINK_KOBJECT_UEVENT` group 1 (what `udevd` and
libudev monitors listen on). The `uevent` file shows the same variables; writing `add`, `change`, … to it sends a
synthetic event (`udevadm trigger`). `/sys/kernel/uevent_seqnum` is the last sequence number. Userspace runs an
unmodified udevd: [architecture.md](../architecture.md#devices-driver-model-sys-and-uevents-decision-2026-12-14).

## Power
`device_power_transition(platform)` suspends every device in reverse registration order (children before parents), runs
`platform` (the sleep state itself, or nothing for `pm_test`), and resumes them in registration order, like Linux's `dpm_list`. Per device: the driver's `suspend`, then the bus's; resume runs
the other way round. The PCI bus saves the 64-byte header, MSI and the MSI-X table, puts the function in **D3hot only
when its driver has `resume` and did not arm it for wake** (`wakeup_armed`) (others keep power and state; the log shows `[PM] <function> entered D3hot`), and
checks the PCI identity and the power capability before attempting D0. After the recovery delay it checks
D0 and the identity again before restoring BARs. Command writes are 16-bit to avoid clearing PCI status.
Memory decoding comes back before the MSI-X table (it lives in a BAR; after S3 the device lost it), bus mastering only
once interrupt restoration succeeded. A missing
MSI-X mapping or changed table length fails resume and the saved table is released on every exit path.

After `make iso`, run `bash tools/test/hardware/pci_resume.sh`. Host checks inject device disappearance, missing
capabilities, a stuck power state and missing MSI-X mappings. QEMU cycles the device tree twice and
checks NVMe and AHCI data after each cycle. Real S3 and s2idle are step 30 ([sleep.md](sleep.md)).

The device cycle in `kernel/power/device_cycle.c` returns the first failure to the caller. A bus
suspend error rolls back the driver. A bus resume error skips that device's driver callback.
Recovery continues for other suspended devices; a `platform` error resumes every device.

Run the host ordering and rollback checks from the repository root:

```sh
mkdir -p build
cc -Wall -Wextra -Werror -Ikernel \
  tools/test/hardware/device_cycle.c kernel/power/device_cycle.c -o build/device_cycle
build/device_cycle
```

Drivers with `suspend` and `resume` (the controller loses its state, so resume programs everything again from the
memory the driver kept): e1000, e1000e (shared core `e1000_quiesce`/`e1000_restore`), igc, r8169, RTL8139 (the NICs reset,
program their rings and station address, unmask interrupts), AHCI (ports stopped, HBA reset, links brought up and
engines started again), NVMe (normal shutdown, then the admin and I/O queues rebuilt as after a timeout), virtio-blk,
virtio-net and virtio-snd (transport restore), xHCI and the USB class drivers, HDA, and the BGA display
([sleep.md](sleep.md#driver-resume)). The other drivers have no `resume`, so their functions keep D0.

`/sys/power/pm_test` takes Linux's levels (`none core processors platform devices freezer`); with `devices`,
`echo mem > /sys/power/state` first freezes other Linux tasks, then syncs the filesystems, stops and drains every disk's request queue and flushes the disks (so no request reaches a
suspended disk until resume starts the queues again), runs the device cycle and returns, as Linux's PM test does. Real sleep states: [sleep.md](sleep.md).
Boot tests: step 6 runs the cycle with the e1000, then reads a sector of `/dev/sda` and pings the gateway
(`OCARINA-DEVICE-POWER-CYCLE-OK`); step 20 runs it on q35 and reads a sector from the AHCI disk and an NVMe disk and pings
through the e1000e and RTL8139 (`OCARINA-DEVICE-POWER-{AHCI,NVME,E1000E,RTL8139}-OK`).

## Shutdown
`device_shutdown_all()` (called by `system_power_down` after the filesystems synced and the disks flushed, and before
`kexec`) walks the devices children first. A bound driver's `shutdown` stops its hardware (NIC reset or receive and transmit
off, AHCI ports stopped, NVMe controller shut down, xHCI halted and reset, HDA in reset), then the bus's `shutdown` runs: PCI
clears Bus Master Enable, so no function writes to memory afterwards. The log line `[device] shutdown hooks ran for N devices`
precedes ACPI S5 (step 20 checks it). Virtio devices and drivers without a hook are covered by the PCI bus-master clear.

## ACPI devices
The battery, AC adapter, thermal zone and video output drivers bind to the `acpi` bus devices of their namespace nodes
(`/sys/bus/acpi/drivers/{battery,ac,thermal,video}`). The power_supply class devices send Linux's uevent variables
(`POWER_SUPPLY_NAME`, `TYPE`, `STATUS`, `PRESENT`, `TECHNOLOGY`, `CAPACITY`, `CAPACITY_LEVEL`, `ONLINE`), and a `change`
uevent whenever the percent or state of a battery or the AC state changes (what UPower listens for). The video driver
makes `/sys/class/backlight/acpi_videoN` (`brightness` as an index into the `_BCL` levels, `actual_brightness` from `_BQC`,
`max_brightness`, `type` firmware), sends `KEY_BRIGHTNESSUP`/`KEY_BRIGHTNESSDOWN` on Notify 0x86/0x87 from a "Video Bus"
evdev device and writes the last level again on resume.

## Not done yet
- Runtime PM (no driver idles its device by itself), the shim's `dev_pm_ops` mapping for Linux drivers (the shim has its
  own device model and does not bind `device_t` yet; needs the fetched `third_party/linux` to build).
- `resume` for virtio-gpu and the DRM display drivers (GPU track).
