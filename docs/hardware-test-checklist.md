# Hardware test checklist

Manual checks that QEMU cannot do. One section per feature: hardware, steps, expected result. A feature is only ✅ in
[backlog.md](backlog.md) when its QEMU check passed in `make test`; the sections here are the real-hardware half.

## Driver power cycle (PWR-3, PWR-6 groundwork)
Hardware: a PC with an Intel NIC (e1000e or I225/I226), a Realtek NIC (RTL8111/8125) if available, and a SATA or NVMe disk.
1. Boot, log in over the serial port or a shell.
2. `echo devices > /sys/power/pm_test; echo mem > /sys/power/state`.
3. Expected: serial shows `[PM] devices suspended` and `[PM] devices resumed`, no `[PM] resume failed`; `[PM] <function> entered D3hot`
   for every function whose driver has `resume` (e1000/e1000e/igc/r8169/RTL8139, AHCI, NVMe).
4. `dd if=/dev/sda of=/dev/null bs=512 count=1` (or the NVMe node) works; `ping` the gateway works over every NIC
   (`ping -I ethN`). The igc and r8169 paths run on real silicon only.

## Power-off and restart (PWR-2)
Hardware: any PC with a FAT or ext4 data disk, an NVMe disk, an xHCI controller and a NIC.
1. `poweroff`, watch the serial log: `[device] shutdown hooks ran for N devices`, then `[ACPI] entering S5 (power off)`.
2. Expected: the machine powers off, the NVMe drive logs a clean shutdown in its SMART data (unsafe shutdowns counter does
   not grow), the next boot finds the filesystems clean. Repeat with `reboot` and with a firmware menu entry that boots again.

## Batteries, AC adapter and lid (PWR-7)
Hardware: a laptop with an ACPI battery and an embedded controller.
1. `cat /sys/class/power_supply/BAT0/{status,capacity,energy_now,power_now}` matches the firmware or the vendor tool.
2. Unplug and replug AC: `/sys/class/power_supply/AC/online` follows, `udevadm monitor` (or a netlink listener) shows
   `change` events for `AC` and `BAT0` with `POWER_SUPPLY_*` variables, and UPower reports the new state.
3. Close and open the lid: `evtest` on the "Lid Switch" device shows `SW_LID` 1 and 0.
4. Let the battery discharge to its low level with the machine busy: the kernel logs `battery critically low` and powers off in order.

## Backlight (PWR-9)
Hardware: a laptop with an ACPI video backlight (`_BCL` and `_BCM`).
1. `cat /sys/class/backlight/acpi_video0/max_brightness`, write values in `0..max` to `brightness`: the panel changes,
   `actual_brightness` follows.
2. Press the brightness hotkeys: `evtest` on "Video Bus" shows `KEY_BRIGHTNESSUP` and `KEY_BRIGHTNESSDOWN` (only on laptops that
   notify the video device; many send the keys through the EC or the keyboard controller instead).
3. After a device power cycle (see above) the panel keeps its brightness.

## Not checkable without hardware (summary)
Intel HWP, AMD CPPC, `intel_idle` tables, real battery and lid behaviour, EC `_Qxx` events, PCI D3hot on igc and r8169 silicon,
xHCI and virtio resume (not written yet), s2idle and S3 (PWR-6, not written yet).
