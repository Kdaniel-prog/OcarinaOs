# Hardware test checklist

Manual checks that QEMU cannot do. One section per feature: hardware, steps, expected result. A feature is only ✅ in
[backlog.md](backlog.md) when its QEMU check passed in `make test`; the sections here are the real-hardware half.

## The lab PC
The owner's test machine (2026-12-17), so each check below names what it covers there:

| Part | Chip | Driver and status |
|------|------|-------------------|
| CPU | Intel Core i5-12400F (Alder Lake, 6 P-cores, no E-cores, no integrated graphics) | SMP, APIC, ACPI: never run on hardware |
| Board | ASUS PRIME B760M-A WIFI D4 (Intel B760 PCH) | xHCI, AHCI, HDA on the PCH |
| GPU | AMD Radeon RX 6500 (Navi 24, `1002:743F`) | firmware framebuffer (UEFI GOP) only; `amdgpu` is GPU-2 ([drivers/gpu-testing.md](drivers/gpu-testing.md#the-lab-pc-backlog-gpu-0)) |
| Disk | 500 GB SATA hard disk | AHCI; the installer's target |
| Ethernet | Realtek RTL8125BG 2.5 GbE | `r8169.c` knows the 8125 registers but not the 8125B PHY setup or its `rtl_nic/rtl8125b-2.fw` PHY firmware, which Linux loads: expect no link until that is added |
| Wi-Fi | Intel Wi-Fi 6 AX201 (CNVi, PCH function `8086:7A70`) | `iwlwifi` through the Linux driver shim, Linux-compat ISO only; needs `iwlwifi-so-a0-hr-b0-*.ucode` |
| Bluetooth | AX201's USB part (Intel `8087:0026`) | Linux `net/bluetooth` through the shim; `btusb` + `btintel` wait for the shim's USB core, so no adapter is driven yet ([drivers/bluetooth.md](drivers/bluetooth.md#what-needs-a-real-adapter-h34)) |
| Audio | Realtek codec on the PCH HDA controller (ALC897 by a review; ASUS says only "Realtek 7.1") | HDA; analog routing never checked on a real codec |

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

## cgroup io.max and io.weight on real disks (CGROUP-2)
Hardware: a PC with an NVMe or SATA SSD (and, if available, a spinning SATA disk) holding a filesystem with a few GiB of free space; QEMU only measured a virtio-blk image.
1. `mkdir /sys/fs/cgroup/a /sys/fs/cgroup/b; echo +io > /sys/fs/cgroup/cgroup.subtree_control`, find the disk's `MAJOR:MINOR` in `/sys/fs/cgroup/io.stat` after some reads.
2. `io.weight`: `echo "$DEV 100" > a/io.weight; echo "$DEV 300" > b/io.weight`; start `dd if=/dev/nvme0n1 of=/dev/null bs=4k iflag=direct` in each (join with `echo $$ > cgroup.procs`) for 20 s.
   Expected: the byte counts in `a/io.stat` and `b/io.stat` (`rbytes`) are close to 1:3 on the SSD; equal weights give 1:1. A spinning disk keeps the ratio too but wastes less seek time with `bs=128k`.
3. `io.max`: `echo "$DEV rbps=10485760" > a/io.max`, repeat the `dd`: it reads about 10 MiB/s (`dd` reports it); `echo "$DEV rbps=max" > a/io.max` restores full speed.
4. Expected on both: no CPU use while a cgroup waits (`top` shows `dd` sleeping, not spinning), and no kernel message.

## cgroup cpuset partitions on real SMP hardware (CGROUP-2)
Hardware: a PC with at least 4 CPU threads (SMT siblings count as separate CPUs; try one physical core and one pair of siblings).
1. `mkdir /sys/fs/cgroup/p; echo +cpuset > /sys/fs/cgroup/cgroup.subtree_control; echo 2-3 > /sys/fs/cgroup/p/cpuset.cpus; echo root > /sys/fs/cgroup/p/cpuset.cpus.partition`.
2. Expected: `cat p/cpuset.cpus.partition` is `root`, `cat /sys/fs/cgroup/cpuset.cpus.effective` is `0-1`, `p/cpuset.cpus.effective` is `2-3`.
3. Join a busy loop to `p` and look at `top` (press `1`): only CPUs 2 and 3 are busy; the rest of the system stays off them (run another busy loop outside `p`: it uses only CPUs 0 and 1).
4. `echo member > p/cpuset.cpus.partition`: the root's effective CPUs are all CPUs again and loops outside `p` may use CPUs 2 and 3.

## Memory cgroups under real memory pressure (CGROUP-2)
Hardware: a PC with 4 GiB of RAM or less and, to test swap, a swap partition; QEMU used 512 MiB guests.
1. `echo +memory > /sys/fs/cgroup/cgroup.subtree_control; mkdir /sys/fs/cgroup/m; echo 256M > m/memory.max; echo 0 > m/memory.swap.max`, join a shell and run a program that allocates and touches 1 GiB.
2. Expected: the program is killed by SIGKILL, `m/memory.events` shows `max`, `oom` and `oom_kill` above 0, the rest of the system is untouched and `memory.current` returns to 0.
3. With `memory.swap.max` left at `max` and a swap partition, the same program finishes, `memory.swap.current` grows and `memory.events` counts `max` but not `oom_kill`.
4. `echo 128M > m/memory.high` instead: the program slows down (it takes seconds longer) and `memory.events high` grows, nothing is killed.
5. With a sibling cgroup holding page cache (`cat big_file > /dev/null` inside it) and `echo 200M > memory.min` in the other sibling of a parent with `memory.max`, the protected sibling's `memory.current` does not fall while the unprotected one gives up pages.

## Install to disk (INST-1)
Hardware: a UEFI PC (Secure Boot off, BOOT-4 is open) with a disk you can erase, or a USB stick or SATA SSD in a spare machine,
and a USB stick for the installer. A BIOS-only PC cannot boot the result yet (no `limine bios-install`).
1. Write `ocarina.iso` to the USB stick (`dd if=ocarina.iso of=/dev/sdX bs=4M conv=fsync` on Linux, or Rufus in DD mode on Windows)
   and boot the PC from it (firmware boot menu, UEFI entry of the stick). With a serial console or the framebuffer log,
   check that `[NVMe]`, `[AHCI]` or `[USB]` lists the target disk (for example `nvme0n1`).
2. In the Limine menu press `e` on `OcarinaOs`, append ` ocarina.install=/dev/nvme0n1` to the `cmdline:` line (use your disk; add
   ` ocarina.install.erase=yes` if it already has partitions or a volume; without it the installer refuses the disk, with it the installer unmounts the disk's volumes first) and press F10 to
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

## Mounted disk removal (H24)
Hardware: a PC with a USB port and two USB sticks you can erase (any size; one with an ext4 or FAT volume, the other with known
contents, for example `dd if=/dev/urandom of=stick-b.img bs=1M count=64` written to it and kept on the host).
1. Boot with stick A plugged in; it is mounted at `/mnt/sdX`. Open a file on it and keep the descriptor (`exec 3< /mnt/sdX/file`).
2. Pull stick A: the log shows `[USB-storage] sdX removed`. Plug stick B into the same port: it gets the same name and number.
3. Expected: reads through descriptor 3 and `cat /mnt/sdX/file` fail with `EIO`, `sync` reports no write to stick B, and
   `cmp` of stick B against `stick-b.img` on another machine finds no difference. Repeat with a USB hub and with a card reader.

## USB headsets, microphones and DACs (H05) — PHYSICAL HARDWARE REQUIRED
Hardware: a USB headset (UAC1, most cheap ones), a UAC2 DAC or interface with an asynchronous feedback endpoint, and a
USB hub. QEMU covers UAC1 playback and, through usbredir test devices, UAC2 and capture; real devices add clock drift,
implicit feedback and quirks.
1. Plug the headset in: the log shows `[ALSA] card N: <product>, playback, capture, M mixer controls`. Run
   `usb_audio_test` from `tools/test/hardware/usb/` (built with `gcc -static`) or `speaker-test -D hw:N -c 2` and
   `arecord -D hw:N -f S16_LE -r 48000 -d 5 test.wav`: the tone is heard, the recording holds your voice.
2. On the UAC2 DAC play 96 kHz 24-bit audio for 10 minutes (`aplay -D hw:N`): no click or XRUN. Feedback drift is
   only visible on real hardware.
3. Change `PCM Playback Volume` and `Switch` with `amixer -c N` and check that the device follows.
4. Pull each device during playback and during recording: the program gets `ENODEV`, the log shows
   `[ALSA] card N disconnected` and, after it exits, `freed`; plug it back in and it works again with the same index.

## USB webcams (H06) — PHYSICAL HARDWARE REQUIRED
Hardware: two USB webcams, one high-speed isochronous (most laptop-style UVC 1.0/1.1 cameras) and one with MJPEG at
1280x720 or more, ideally one UVC 1.5 camera, and a USB hub. QEMU covers both transfer kinds, YUYV and MJPEG through
usbredir test cameras; real cameras add bandwidth limits, their own descriptor quirks and real controls.
1. Plug the camera in: the log shows `[V4L2] videoN: <product> (uvcvideo, usb-<path>)`. Run `v4l2_test /dev/videoN`
   (`tools/test/hardware/usb/v4l2_test.c`, built with `gcc -static`): QUERYCAP and STREAM pass and the controls list.
2. Stream 640x480 YUYV and 1280x720 MJPEG for 10 minutes each (`v4l2-ctl -d /dev/videoN --set-fmt-video=...
   --stream-mmap --stream-count=18000`): the frame rate holds and no frame has `V4L2_BUF_FLAG_ERROR`. Save a JPEG
   frame (`--stream-to=frame.jpg --stream-count=1`) and check that it shows the scene.
3. Change brightness, contrast and the automatic white balance with `v4l2-ctl -c` while streaming: the picture follows.
4. Stream from both cameras at once on one hub: both keep their frame rate, or the second `STREAMON` fails cleanly
   when the bus has no bandwidth left.
5. Pull each camera while it streams: the program's `DQBUF` fails with `EIO` or `ENODEV`, the log shows
   `[V4L2] videoN disconnected` and, after it exits, `freed`; plug it back in and it streams again.

## System sleep: S3 and s2idle (PWR-6)
PHYSICAL HARDWARE REQUIRED. QEMU covers S3 and s2idle on q35 (step 30, [drivers/sleep.md](drivers/sleep.md)); real
firmware, chipsets and devices are not covered there.
Hardware: the lab PC (B760, desktop: S3 in its firmware, no lid), and a 2020+ laptop with only Modern Standby (s2idle)
if one is available. Attach a USB keyboard, a USB stick, the SATA disk, Ethernet, and play sound through HDA.
1. `cat /sys/power/state /sys/power/mem_sleep`: expected `freeze mem` and `s2idle [deep]` on the lab PC; on an
   s2idle-only laptop `[s2idle]` alone.
2. `echo +20 > /sys/class/rtc/rtc0/wakealarm; echo mem > /sys/power/state` ten times in a row. Expected: the fans and
   the power LED go off (real S3: measure the wall power, under 3 W), the RTC wakes the machine each time, the log shows
   `[sleep] resumed from S3`, `/sys/devices/system/cpu/online` lists every CPU, `date` matches a wall clock, and the
   checks of step 30 pass by hand: write and read a disk marker, ping the gateway, type on the USB keyboard, play
   sound, the screen comes back.
3. Wake by the power button, by a USB key press (needs the firmware's USB wake setting), and by the PS/2 keyboard if
   the board has one. Expected: each wakes from S3 and from `freeze`.
4. Plug a USB stick in while asleep. Expected: it shows up as a new disk after resume; the one attached before keeps
   its name.
5. s2idle-only laptop: `echo freeze > /sys/power/state`, close and open the lid, press a key. Expected: wake on each;
   the LPS0 `_DSM` calls are logged and the platform's S0ix residency counter grows (Intel `SLP_S0` residency through
   the PMC, not readable by OcarinaOs yet: check the power draw instead, about 1 W).
6. EC wake events on laptops (battery, AC plug, `_Qxx`): plug the AC adapter during s2idle and S3. Expected: the
   battery state is right after resume; whether it wakes depends on the firmware.
7. Note every quirk: a resume that hangs (screen black, no ping), a device that fails (`resume failed` in the log), a
   chipset register the firmware leaves wrong (like QEMU's PCIEXBAR, see sleep.md).

## Bluetooth adapter (H34–H37)
PHYSICAL HARDWARE REQUIRED. Hardware: the lab PC's AX201 (USB `8087:0026`, behind the board's internal USB 2.0 header),
a Bluetooth keyboard and mouse, a stereo headset with a microphone, and a phone. Needs the shim's USB core with
`btusb` and `btintel` linked ([drivers/bluetooth.md](drivers/bluetooth.md#what-needs-a-real-adapter-h34)) and the
`intel/ibt-*.sfi` and `.ddc` files from linux-firmware in `/lib/firmware` (the AX201 asks for `ibt-19-0-4`,
`ibt-0040-1050` or `ibt-0180-4150` depending on the platform; Linux's own `dmesg` on the lab PC names the one).
1. Boot the Linux-compat image. Expected log: `Bluetooth: hci0: Found device firmware: intel/ibt-....sfi`,
   `Waiting for firmware download to complete`, `Firmware loaded in ... usecs`, then `hci0` in `btmgmt info` with the
   adapter's address.
2. Firmware retries: rename the `.sfi` file and boot: `btintel` reports the missing file once and the adapter stays
   down, no retry loop (`top` idle). Restore the file and replug (or `echo 1 > /sys/bus/usb/devices/<port>/remove`
   and rescan): firmware loads.
3. Power and reset: `btmgmt power off`, `btmgmt power on` ten times; `hciconfig hci0 reset`; each ends powered with
   no `Bluetooth: hci0: command 0x... tx timeout`.
4. Scan and pair: `btmgmt find` lists the phone; pair from OcarinaOs (accept on both sides), then pair again and
   reject on the phone: the second attempt fails and stores no key. `btmgmt unpair` removes the bond.
5. Input (H36): pair the keyboard and mouse; `evtest` shows their `/dev/input/eventN`; hold a key and switch the
   keyboard off: `evtest` shows the key release.
6. Audio (H37): with bluetoothd and PipeWire, play music to the headset (A2DP, SBC and AAC), switch to the headset
   profile (HFP, mSBC or CVSD) and record from its microphone, switch back; turn the headset off and on: it reconnects
   and playback continues.
7. Removal: with the keyboard connected, disable the adapter in the firmware setup or unplug the M.2 card's USB
   header: `hci0` disappears, the keyboard's node is removed and no key stays held.

## Not checkable without hardware (summary)
Intel HWP, AMD CPPC, `intel_idle` tables, real battery and lid behaviour, EC `_Qxx` events, PCI D3hot on igc and r8169 silicon,
S3 and s2idle on real firmware with real devices, S0ix residency and EC wake events (PWR-6), io.weight and io.max on real disks, cpuset
partitions and memory cgroups under real pressure (CGROUP-2), USB audio clock drift and real headsets (H05), real webcams and their controls (H06), the Bluetooth USB transport and audio (H34, H37).
