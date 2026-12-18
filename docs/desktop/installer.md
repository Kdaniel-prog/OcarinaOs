# Installer and root on disk (INST-1)

Until INST-1 everything ran from RAM: Limine loaded the kernel and every program as boot modules and `/` was a ramfs.
Now a live session can install itself onto a disk, and the installed system boots from that disk alone with `/` on ext4.
There is no installer UI yet (the OOBE disk page waits for the UI phase); the installer is a command-line program.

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
`/sbin/ocarina-install /dev/<disk> [--erase] [--power-off]` (the live ISO has it as a boot module).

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
5. marks the device mounted, so `disk_mount_all` does not mount it a second time at `/mnt/<device>`.

Failures (no partition with that GUID, unknown filesystem, anything but `PARTUUID=`) are logged as
`[VFS] root=...: ..., staying on the boot ramfs`; without modules init then fails to start and the kernel panics as before.
No `root=` means nothing changes. `init=` works as before and is looked up in the new root. The installed Limine entry has no
module lines, so the installed system holds no copy of the programs in RAM.

## `mount(2)`
`mount(source, target, fstype, 0, NULL)` for a block device node: needs `CAP_SYS_ADMIN`, flags must be 0 (`EINVAL`), `fstype` and
`data` are ignored and the filesystem is probed (`ext2/3/4`, exFAT, NTFS, FAT), `ENOTBLK` for other sources, `EBUSY` when the
device is mounted, `EINVAL` when no filesystem is found.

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
   the next mount reuses. `disk_unmount` clears the device's `mounted` flag and drops the mount's device reference, so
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
BIOS boot (`limine bios-install`, a BIOS boot partition), a swap partition, a boot entry through efivarfs (BOOT-3; today the
removable-media path is used), installing beside an existing OS (NTFS and ext4 shrinking, reusing its ESP, a Limine entry for it),
the OOBE disk page, `/etc/fstab`-style mounting of the ESP at `/boot/efi`, and unmounting the target volumes before power-off.
