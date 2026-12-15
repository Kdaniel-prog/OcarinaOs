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

## Install to disk (INST-1)
Hardware: a UEFI PC (Secure Boot off, BOOT-4 is open) with a disk you can erase, or a USB stick or SATA SSD in a spare machine,
and a USB stick for the installer. A BIOS-only PC cannot boot the result yet (no `limine bios-install`).
1. Write `ocarina.iso` to the USB stick (`dd if=ocarina.iso of=/dev/sdX bs=4M conv=fsync` on Linux, or Rufus in DD mode on Windows)
   and boot the PC from it (firmware boot menu, UEFI entry of the stick). With a serial console or the framebuffer log,
   check that `[NVMe]`, `[AHCI]` or `[USB]` lists the target disk (for example `nvme0n1`).
2. In the Limine menu press `e` on `OcarinaOs`, append ` ocarina.install=/dev/nvme0n1` to the `cmdline:` line (use your disk; add
   ` ocarina.install.erase=yes` if it already has partitions, the installer refuses a disk with a mounted partition) and press F10 to
   boot. The installer service starts, installs and powers the PC off. Do **not** pick the USB stick.
3. Expected log: `[installer] GPT written on ...`, `ESP ready`, `root ready: ext4 with N files copied`, `installed: boot with root=PARTUUID=<guid>`.
   The PC powers off by itself afterwards; then remove the USB stick.
4. On another Linux machine (disk attached) or in a Linux live session: `sgdisk -v /dev/sdX`, `fsck.fat -n /dev/sdX1`,
   `e2fsck -fn /dev/sdX2` must be clean; the ESP holds `EFI/BOOT/BOOTX64.EFI`, `boot/ocarina.elf` and `boot/limine/limine.conf`.
5. Boot the PC from the internal disk (firmware boot menu, "UEFI OS" or the disk's removable-media entry): the Limine menu shows
   `OcarinaOs`, the log shows `[VFS] root on <device> (PARTUUID=...)` and init starts its services without the stick.
6. Press the power button once (orderly power-off: init, `sync`, ACPI S5), then check the disk from the Linux machine: `dumpe2fs -h`
   says `Filesystem state: clean` without `needs_recovery`, `debugfs -R "ls /etc/ocarina/services"` lists the services and
   `e2fsck -fn` is clean. (A file written by the running system needs a shell in the installed system, which does not exist yet.)
7. Repeat on a disk with 4096-byte sectors if you have one (some enterprise NVMe) and on a SATA SSD (AHCI). Firmware that only
   lists boot entries from NVRAM (not the removable-media path) needs a manual entry until BOOT-3 writes one through efivarfs.

## Not checkable without hardware (summary)
Intel HWP, AMD CPPC, `intel_idle` tables, real battery and lid behaviour, EC `_Qxx` events, PCI D3hot on igc and r8169 silicon,
xHCI and virtio resume (not written yet), s2idle and S3 (PWR-6, not written yet).
