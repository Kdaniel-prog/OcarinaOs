# Driver model

Code: `kernel/device/device.c` (devices, buses, drivers, binding, power order), `kernel/device/power.c`
(`/sys/power`), `kernel/device/uevent.c`, `kernel/device/cpu.c`, `hal/bus/pci_bus.c`, the virtio bus in `hal/bus/virtio.c`, `hal/usb/usb_bus.c`,
`hal/platform/acpi_bus.c`. sysfs itself is in [filesystems.md](../filesystems.md#sysfs).

The model follows Linux's `struct device` / `struct bus_type` / `struct device_driver` / `struct class` closely enough
that `/sys` reads the same as on Linux, which is what libdrm, libinput, udev and PipeWire walk.

## Objects
- **`device_t`**: name, parent, bus *or* class, `type_name` (DEVTYPE), the bus object (`bus_data`), driver data,
  optional device number. Embedded in the bus object (PCI function, USB device,
  interface, block device, network interface), so no extra allocation. Reference counted: `device_add` takes one for
  the tree, each child holds one on its parent, `release` frees the containing object.
- **`bus_type_t`**: `match` (returns the driver's ID entry), `uevent`, bus power callbacks, common attributes.
- **`device_driver_t`**: name, bus, ID table, `probe` (0 binds, `-ENODEV` lets the next driver try), `remove`,
  `power` (`suspend`/`resume`, the Linux `dev_pm_ops` subset in use).
- **`device_class_t`**: `drm`, `net`, `block`, `sound`, `mem`, `input`. A class device gets `/sys/class/<class>/<name>`,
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
| `acpi` | namespace devices with a `_HID`, below `LNXSYSTM:00`, named `<HID>:<instance>` | `_HID` strings (no driver yet: PWR-7) |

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
`device_power_debug_cycle()` suspends every device in reverse registration order (children before parents) and resumes
them in registration order, like Linux's `dpm_list`. Per device: the driver's `suspend`, then the bus's; resume runs
the other way round. The PCI bus saves the 64-byte header, MSI and the MSI-X table, puts the function in **D3hot only
when its driver has `resume`** (others keep power and state), and restores in Linux `pci_restore_state` order
(header from the top down, command last, after waiting 10 ms out of D3hot). No driver implements `resume` yet.

`/sys/power/pm_test` takes Linux's levels (`none core processors platform devices freezer`); with `devices`,
`echo mem > /sys/power/state` runs the device cycle and returns, as Linux's PM test does. Real sleep states are PWR-6.
Boot test: step 6 runs the cycle, then reads a sector of `/dev/sda` and pings the gateway
(`OCARINA-DEVICE-POWER-CYCLE-OK`).

## Not done yet
- Driver `shutdown` hooks (PWR-2), runtime PM, the shim's `dev_pm_ops` mapping for Linux drivers, driver `resume`
  implementations.
- Probes of the converted drivers report success even when their attach fails (their attach functions return void).
