# Installer and root on disk (INST-1)

Until INST-1 everything ran from RAM: Limine loaded the kernel and every program as boot modules and `/` was a ramfs.
Now a live session can install itself onto a disk, and the installed system boots from that disk alone with `/` on ext4.
The installer is a command-line program; the setup wizard's Disk page plans the partitions and its Install page runs it
([setup-wizard.md](setup-wizard.md#install)).

## Design
| Part | Where | Why there |
|------|-------|-----------|
| Partitioning, FAT32 and ext4 creation, tree copy | `distribution/installer/` (freestanding C, no libc) | The kernel only exposes devices ([architecture.md](../architecture.md)); the formatters need no kernel internals, only `/dev/<disk>` and the Linux block ioctls |
| `mount(2)` | `kernel/compatibility/linux/file/filesystem/filesystem_syscalls.c` | The installer fills the new volumes through the existing kernel FAT32 and ext4 drivers, so no second file writer exists |
| `root=PARTUUID=` | `kernel/vfs/mount/root_mount.c`, `kernel/core/boot_parameters.c` | The kernel must find `/` before init starts |
| Partition GUIDs | `kernel/block/partition.c` | `block_device_t.partition_guid` holds the GPT unique GUID |

`unmodified sgdisk/mkfs.ext4` (the backlog idea) were not used: they are dynamic programs with many libraries, the ISO ships none
of them, and the formatters are small. The host's `sgdisk`, `fsck.fat` and `e2fsck` check their output in the test.

## `ocarina-install`
`/sbin/ocarina-install /dev/<disk> | --plan <file> | --from-command-line [--erase] [--configured] [--progress <fd>] [--power-off]`
(the live ISO has it as a boot module). A disk alone means the whole-disk plan: a new GPT, a 512 MiB ESP and an ext4 root
over the rest. `--plan` carries out the [partition plan](#partition-plan) the setup wizard wrote; `--configured` leaves the
`setup` service out of the copy, because the wizard already ran; `--progress` writes the [progress stream](#progress-stream)
to that descriptor.

**Unattended start.** The ISO also ships the init service `installer` (`/sbin/ocarina-install --from-command-line --power-off`).
It reads `/proc/cmdline`: with `ocarina.install=/dev/<disk>` on the boot entry's kernel command line it installs onto that disk
(`ocarina.install.erase=yes` allows overwriting a disk that already has partitions) and powers off; without the word it exits at
once and does nothing. This is how a real PC installs without a keyboard shell: edit the Limine entry (`e`) and append the word.
The service file is not copied to the installed system.

1. Refuses a disk with a mounted partition (`BLKRRPART` answers `EBUSY` before anything is written) and a disk that already has
   an MBR signature or GPT unless `--erase` is given. The disk must hold 1 GiB (ESP and at least 256 MiB root) and have 512 or
   4096-byte sectors.
2. Writes the GPT (`gpt.c`): protective MBR, primary and backup header and entry array, random GUIDs, everything 1 MiB aligned:
   partition 1 is the 512 MiB EFI System Partition, partition 2 (type "Linux x86-64 root") takes the rest, at most 8 TiB.
   The first and last MiB are zeroed first. `BLKRRPART` makes the kernel create `/dev/<disk>1` and `/dev/<disk>2`
   (`/dev/nvme0n1p1` for names ending in a digit).
3. Formats partition 1 as FAT32 (`fat32.c`, 4 KiB clusters, two FATs, backup boot sector, FSInfo, volume label entry),
   mounts it at `/mnt/target-esp` and copies Limine (`/boot/limine-bootx64.efi` to `EFI/BOOT/BOOTX64.EFI`, the removable-media
   path every UEFI firmware tries), the kernel (`/boot/ocarina.elf` to `boot/ocarina.elf`) and writes
   `boot/limine/limine.conf` with `cmdline: root=PARTUUID=<guid of partition 2>`.
4. Formats partition 2 as ext4 (`ext4*.c`) and mounts it at `/mnt/target`. The copy takes everything below `/` except the
   run-time directories and the two files already on the ESP, keeps modes and symbolic links, and creates empty `dev`, `proc`,
   `sys`, `run`, `mnt` and `tmp` (1777). Because the live session's `/boot`, `/sbin/init`, `/lib` and `/etc/ocarina/services` are
   its boot modules, the installed root holds exactly what the ISO booted.
5. `sync`, then with `--power-off` it sends `SIGTERM` to init (the orderly power-off of [init.md](../kernel/init.md)).

Before it writes, the installer reads `/proc/mounts`: a mounted volume of the target disk (the whole disk or one of its
partitions, `distribution/installer/volumes.c`) counts as data like a partition table does, so `--erase` is needed, and with it
the installer unmounts each one (`[installer] unmounted /mnt/<device>`) before `BLKRRPART`. A volume still in use stops it with
`[installer] FAILED: a volume of the disk is in use`.

Progress lines on the serial port: `[installer] GPT written on ...`, `ESP ready`, `root ready: ext4 with N files copied`,
`installed: boot with root=PARTUUID=...`, or `[installer] FAILED: <step>`.

### Partition plan
A text file (`distribution/installer/plan.c`), one setting or operation per line; sizes and starts are MiB from the start
of the disk:
```
disk=/dev/nvme0n1
table=keep                      # or new: a new, empty GPT (then only create lines)
erase=yes                       # the user agreed that data is lost; without it a plan that deletes data is refused
use number=1 mount=/boot/efi    # an existing partition with its data (here another system's ESP)
format number=4 filesystem=ext4 mount=/home
delete number=5
create start=614400 size=rest filesystem=ext4 mount=/ label=OcarinaOs
```
Operations: `create` (a new partition in free space, formatted; `size=rest` runs to the next partition or the end),
`format` (an existing partition formatted again), `use` (mounted as it is) and `delete`. File systems: `ext4`, `fat32`,
`swap` (the util-linux `mkswap` header, `swap.c`). Mount points: `/`, `/home`, `/boot/efi`, `none`. `label=` takes the
rest of the line (a GPT name, 36 characters at most). Rules checked before anything is written: exactly one `/` (a new
ext4), exactly one `/boot/efi` (FAT32), at most one `/home` (ext4), no overlapping or out-of-disk partitions.
`plan_table.c` applies the lines to the GPT entries; `target.c` formats, fills the ESP and the root and writes
`/etc/fstab` with a `PARTUUID=` line for every mount point but `/` and for every swap partition.

### Progress stream
With `--progress <fd>` the installer writes one line whenever a value changes:
`progress <percent> <step>`, where the step is `disk` (partition table, ESP, root format), `system` (the live root
without `/etc` and `/home`), `account` (`/etc` and `/home`: the account and every setup answer) or `finish` (`sync`);
then `installed` or `failed <step>`. The wizard turns them into its progress bar, the step list and the time left.

### Dual boot
`boot_menu.c` writes `boot/limine/limine.conf` on the ESP: OcarinaOs first, then a chainload entry for every boot loader
found on a reused ESP: Windows Boot Manager (`EFI/Microsoft/Boot/bootmgfw.efi`) and Linux loaders in
`EFI/<distribution>/` (the shim first, for Secure Boot). Another system's fallback loader in `EFI/BOOT/BOOTX64.EFI` is
kept as `EFI/BOOT/OLDBOOT.EFI` ("Previous boot loader") before Limine takes its place.

### Mounts at boot
`ocarina-mount` (`mount_all.c`, the `mounts` init service) reads the `PARTUUID=` lines of `/etc/fstab`, mounts each
partition at its mount point and turns on its swap; other sources (`LABEL=`, `/dev/...`) are skipped. `/` itself comes
from `root=PARTUUID=` on the kernel command line.

### Formatters
- **FAT32**: fatgen103 layout; `fsck.fat -n` accepts it. Clusters are 4 KiB (one sector on 4Kn disks); the ESP is large enough
  that it always has more than 65525 clusters.
- **ext4**: 4 KiB blocks, 32768 blocks and 8192 inodes (256 bytes) per group, no flex_bg, no resize inode. Features:
  `has_journal ext_attr dir_index filetype extent sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`.
  Group 0 is fully written (bitmaps, zeroed inode table, root, lost+found, 16 MiB journal, or 4 MiB below 1 GiB). Other groups are
  lazy (`INODE_UNINIT | BLOCK_UNINIT`, inode table not written) like `mke2fs`'s `lazy_itable_init`, so formatting does not write the inode tables of a large disk; the last group is written because `e2fsck` expects its padding bits. Backup superblocks and descriptor
  tables sit in the sparse_super groups. All checksums are crc32c. The descriptor table is static (64K groups, 8 TiB).
  `e2fsck -fn` accepts the result, and so does the kernel's ext4 driver, which mounts it read-write.

## Boot from disk
`root=PARTUUID=<guid>` on the kernel command line (`boot_parameters_string`). After the disk drivers have run, `root_filesystem_mount()`:
1. finds the partition by its GPT unique GUID (`block_device_find_by_partition_guid`, a scan of the block registry);
2. probes its filesystem with the same list the `/mnt/<device>` auto-mount uses (`disk_mount_at`);
3. mounts it as `/` (`vfs_mount("/", ...)`: the new root replaces the old root dentry; the boot ramfs stays alive);
4. creates `/sys /dev /proc /run /tmp /mnt` on the new root if missing and mounts the boot ramfs directories of the same name
   on them, so `/sys`, `/dev`, `/proc` (and the cgroup mount below `/sys`) survive and `/run`, `/tmp` stay in RAM;
5. keeps the device claimed (`block_device_claim` in `disk_mount_at`), so `disk_mount_all` does not mount it a second time at `/mnt/<device>`.

Failures (no partition with that GUID, unknown filesystem, anything but `PARTUUID=`) are logged as
`[VFS] root=...: ..., staying on the boot ramfs`; without modules init then fails to start and the kernel panics as before.
No `root=` means nothing changes. `init=` works as before and is looked up in the new root. The installed Limine entry has no
module lines, so the installed system holds no copy of the programs in RAM.

## `mount(2)`
`mount(source, target, fstype, 0, NULL)` for a block device node: needs `CAP_SYS_ADMIN`, flags must be 0 (`EINVAL`), `fstype` and
`data` are ignored and the filesystem is probed (`ext2/3/4`, exFAT, NTFS, FAT), `ENOTBLK` for other sources, `EBUSY` when the
device is mounted or swap (one claim per device, taken atomically before the probe), `EINVAL` when no filesystem is found.

## `umount2(2)`
`umount2(target, 0)` needs `CAP_SYS_ADMIN`; other flags (`MNT_FORCE`, `MNT_DETACH`, `MNT_EXPIRE`, `UMOUNT_NOFOLLOW`) give `EINVAL`.
`vfs_unmount` (`kernel/vfs/vfs.c`, Linux `do_umount`):
1. `EINVAL` unless target is the root of a mount above another directory (not `/`) whose filesystem has an `unmount` operation
   (ext4, FAT, exFAT, NTFS; ramfs and cgroup2 have none).
2. Frees the unreferenced cached dentries below the mount root (`dentry_prune_subtree`, a pass over the unused list per
   directory level). A dentry still referenced (an open file, a working directory) pins the root: `EBUSY`, as is a mount on top
   of a directory inside it.
3. Hides the mount from path walks and calls the filesystem's `unmount`. It writes everything back like `sync` (the ext4 journal is
   committed and emptied, FAT and exFAT clear their dirty bits, the disk cache is flushed); a write error is logged but does not
   stop the umount, so a failing disk can still be replaced. Then it checks its node table: any node in use besides the root
   (and ext4's journal), a mapped file for example, gives `EBUSY` and the mount comes back. ext4 also takes the volume off the
   commit thread's list under `commit_list_lock`, which the thread holds across a commit pass, and removes
   `/proc/fs/jbd2/<device>-<inode>/`.
4. On success the filesystem has freed its nodes and volume; the VFS drops the mount's dentries and frees the table slot, which
   the next mount reuses. `disk_unmount` gives the device's claim back (`block_device_unclaim`) and drops the mount's device reference, so
   `BLKRRPART` works again. The kernel logs `[VFS] Unmounted <path>`.

`/proc/mounts` and `/proc/self/mountinfo` name a volume's source `/dev/<device>`, which is how the installer finds the mounts of its
target disk.

## Dirty and clean state (REL-1)
The kernel's ext4 driver sets the journal's recover flag while it writes and clears it, with the journal empty, in `sync`;
FAT32 clears FAT[1]'s dirty bit in `sync`. `reboot(2)` power-off and restart call `vfs_sync_all()` first, so after an orderly
power-off the host sees `Filesystem state: clean` without `needs_recovery` on ext4 and a clean `fsck.fat -n`. Step 23 checks both
after each boot; step 6 checks FAT32 after `poweroff -f`.

## Test (smoke step 26, `tools/test/system/install_test.sh`)
`make iso-install-test` adds `distribution/userspace/install_test/` (a service of the live session) to the ISO. Per variant (virtio-blk,
NVMe, NVMe with 4096-byte sectors; each on its own empty 2 GiB disk, UEFI with OVMF, protected CPU):
1. Boot with the ISO: the service runs the installer on the disk, writes a file to the new root and powers off.
2. The host checks `sgdisk -v` and the partition types (512-byte disks), `fsck.fat -n` on the ESP, `e2fsck -fn` and
   `Filesystem state: clean` on the root, and reads the first-boot file with `debugfs`.
3. Boot again without the ISO: the kernel logs `[VFS] root on <device> (PARTUUID=<the installer's GUID>)`, init starts its services
   from the disk, the service finds the first file (`OCARINA-INSTALL-PERSISTENT-FILE-OK`), writes a second one and powers off.
4. The host repeats the checks and reads the second file.

The NVMe variant's disk starts as one whole-disk ext4 volume (host `mkfs.ext4`), which the kernel mounts at `/mnt/nvme0n1`.
Before installing, the service makes it its working directory and checks that `umount2` says `EBUSY`, runs the installer without
`--erase` and checks that it refuses, then installs with `--erase`; the log must show the installer unmounting the volume and
`[ext2] unmounted nvme0n1`.

A fourth variant, `command-line` (`make iso-install-command-line`), boots the release ISO with `ocarina.install=/dev/vda
ocarina.install.erase=yes` on the entry: the installer service installs and powers off alone; the host checks the disk and a boot
without the ISO mounts the root by PARTUUID. The three other variants prove the service stays idle without the word.

Real hardware (USB stick, BIOS machines) is in [hardware-test-checklist.md](../hardware-test-checklist.md#install-to-disk-inst-1).

## What is left (INST-1 remainder)
BIOS boot (`limine bios-install`, a BIOS boot partition), a boot entry through efivarfs (BOOT-3; today the removable-media
path is used), shrinking an NTFS or ext4 partition to make room beside another system (today "Install beside" needs free
space on the disk), and unmounting the target volumes before power-off.
