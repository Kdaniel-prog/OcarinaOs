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

## Not checkable without hardware (summary)
Intel HWP, AMD CPPC, `intel_idle` tables, real battery and lid behaviour, EC `_Qxx` events, PCI D3hot on igc and r8169 silicon,
xHCI and virtio resume (not written yet), s2idle and S3 (PWR-6, not written yet), io.weight and io.max on real disks, cpuset
partitions and memory cgroups under real pressure (CGROUP-2).
