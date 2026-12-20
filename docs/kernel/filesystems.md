# Filesystems (phase H5)

All files go through the VFS in `kernel/vfs/`. Linux and NT syscalls use the same vnodes and open file descriptions.
Disk filesystems sit on the block layer (`block_device_find`, `block_read`, `block_write`, see
[drivers/storage.md](../drivers/storage.md)).

## VFS
The VFS follows Linux's split into three reference-counted objects ([architecture.md](../architecture.md)):

| Object | Linux name | Role |
|--------|------------|------|
| `vnode_t` + `vnode_ops_t` (`vfs.h`) | inode | One per file: type (`VFS_TYPE_REG/DIR/LNK/CHR/BLK/FIFO/SOCK`), size, mode, owner, link count, and the operations `open`, `close`, `release`, `read`, `write`, `lookup`, `readdir`, `create`, `unlink`, `rename`, `symlink`, `readlink`, `truncate`, `sync`, `page`, `read_page`, `ioctl`, `mmap_phys`, `mmap_redirect`. A missing operation means "not supported". |
| `dentry_t` (`dentry.c`) | dentry | A name in a directory: parent dentry, name, vnode (or none: a negative entry). Holds a reference on its parent and its vnode. Doubles as the name cache. |
| `open_file_t` (`kernel/compatibility/linux/file/fd.h`) | `struct file` | One open file description: vnode, dentry, offset, flags. Shared by `dup`, `fork` and `SCM_RIGHTS`; reference counted by the descriptors that point at it. |

- **Vnode lifetime:** `vnode_retain` / `vnode_release`. Every `lookup`, `create` and `mmap_redirect` result carries a
  reference for the caller, and dentries, open files, memory regions, the cwd walk and mount points hold their own.
  When the count reaches zero the VFS writes the vnode's dirty mapped pages back and calls its `release` operation,
  which frees it from the filesystem's node cache, or destroys the file when its last link is gone (unlinked while
  open). `release` may sleep on the volume lock; `VNODE_FLAG_RELEASE_PENDING` keeps a second release from starting
  meanwhile, and `vnode_release_finish` tells it whether someone took a new reference while it slept.
- **Device opens:** `open(vnode, file)` and `close(vnode, file)` run once per open file description, so a driver can
  keep per-open state (DRM, ALSA, evdev). DRM's `open` also installs its own file operations (ioctl, read, poll
  per open file) and its release ends with `vnode_file_release`, which drops the node and dentry references. A memory mapping holds the vnode, not the open file, so `close` runs at the
  last descriptor close even while a mapping stays (Linux keeps the file until `munmap`).
- **Mount table:** `vfs_mount(path, root)` covers a directory. The root of a mount is a dentry named after the mount
  point whose parent is the mount point's parent, so `..` and path names work across mounts. `unlink`, `rmdir` and
  `rename` of a mount point give `EBUSY`; `rename` across mounts gives `EXDEV`.
- **Path walk** (`vfs_lookup`, `vfs_lookup_no_follow`, `vfs_lookup_dentry`): `.`, `..`, symlinks (at most 40 per
  walk, then `VFS_ERROR_LOOP`) and mount points, over the dentry cache. `..` follows the dentry parent, so it is
  resolved after the symlinks before it (Linux namei); the Linux personality appends paths to the cwd or dirfd name
  without folding `..` (`vfs_path_append`). `unlink`, `rmdir`, `rename` and the create calls reject `.` and `..` as
  the last component with Linux's errors, and `rename` refuses a directory into its own subtree.
- `vfs_sync`, `vfs_sync_all`: `fsync`, `fdatasync`, `syncfs` and `msync(MS_SYNC)` write the file's dirty mapped pages
  and call its `sync` operation; `sync` does that for every mount. Each filesystem writes its metadata back, then
  `block_flush` drains the drive's write cache.

Device nodes carry `represented_device` (Linux `new_encode_dev` packing of major:minor, helpers
`vfs_device_encode/major/minor`), reported as `st_rdev`. `mmap_redirect` gets the open file and lets a node that selects an object by mmap
offset (DRM GEM) hand the mapping the object's own vnode, so the region holds the object until `munmap`; it fails
with the driver's error (`EINVAL` unknown offset, `EACCES` object of another file). Mappings of such objects must be
`MAP_SHARED` and fit inside the object (`EINVAL` otherwise, as Linux `drm_gem_mmap_obj`).
`read_page` hands out a file page for read-only sharing by private mappings: ramfs pages, boot-module pages, or the
page cache (`page_cache.c`) for ext4, FAT, exFAT and NTFS
([memory.md](memory.md#user-memory-copy-on-write-and-the-page-cache)). `page` does the same for `MAP_SHARED`
(ramfs, memfd, and the page cache of ext4, FAT and exFAT, see [Durability](#durability-and-corrupt-disks)).

| Filesystem | Where | Contents |
|------------|-------|----------|
| ramfs (`ramfs.c`) | `/` | In-memory tree. Limine modules show up as read-only files without a copy, placed by their command line: `<name>` in `/boot`, `lib:<name>` in `/lib/x86_64-linux-gnu` (`ld:<name>` also in `/lib64`), `firmware:<name>` in `/lib/firmware`. Also anonymous files for `memfd_create` and shared anonymous mappings, and the `S_IFSOCK` files AF_UNIX `bind` creates. |
| devfs (`devfs.c`) | `/dev` | `null`, `zero`, `random`, `urandom` ([kernel-hardening.md](kernel-hardening.md#random-numbers-sec-5)), `serial`, `clipboard`, `fb0`, `input/event{0,1}`, `shm`. Drivers add their own nodes: `input/event2+` per HID device ([drivers/input.md](../drivers/input.md)), `snd/*` ([drivers/audio.md](../drivers/audio.md)), `dri/*`, and block devices (below) |
| procfs (`procfs.c`) | `/proc` | `version`, `cmdline`, `meminfo`, `memory_tags` ([memory.md](memory.md)), `sysrq-trigger` (key `c` only, [crash-capture.md](crash-capture.md)), `self/status`. The Linux personality answers `/proc/self/{exe,cwd,fd/N}` links itself. |
| sysfs (`sysfs.c`) | `/sys` | Linux device tree subset for device discovery; see [sysfs](#sysfs). |
| pstore (`pstore.c`, `pstore_efi.c`, `pstore_ram.c`) | `/sys/fs/pstore` | the console log saved by the last kernel panic, with Linux's file names; unlink erases the stored copy ([crash-capture.md](crash-capture.md)) |
| ext2/3/4 (`ext2.c`) | `/mnt/<device>` | ext4 read and write with a journal; ext2/ext3 read-only |
| FAT16/FAT32 (`fat.c`) | `/mnt/<device>` | read and write |
| exFAT (`exfat.c`) | `/mnt/<device>` | read and write |
| NTFS (`ntfs.c`) | `/mnt/<device>` | read-only |

### ramfs directories
ramfs directory entries live in two global hash tables, keyed by (directory, name) and (directory, cookie), allocated
on the first entry and sized from RAM (one bucket per 64 pages, 256 to 16384). Each entry gets an increasing cookie
when it is linked, and each directory keeps its entries in cookie order. The `getdents` position is the cookie of
the last entry returned (plus 2, after `.` and `..`), so unlinking or creating names during a directory scan never
skips or repeats a surviving entry, as on Linux.

### Boot archives
A Limine module whose command line is `archive:<name>` is a cpio archive in the `newc` format (what `cpio -H newc` and
Linux initramfs use) that `boot_archive_install` (`kernel/vfs/pseudo_filesystems/ramfs/boot_archive.c`) unpacks into
the ramfs at boot: directories, regular files (their data stays in the module's memory) and symbolic links; missing
parent directories are created, other entry types are refused. The log says `[VFS] archive: unpacked <name>` or `damaged <name>`.
`tools/cpio_archive.py` packs them at build time. The release ISO carries three: `keymaps` (the compositor's keymaps,
[compositor.md](../desktop/compositor.md#keyboard-layouts)), `zoneinfo` (`/usr/share/zoneinfo`) and `voice` (the voice
service, [voice.md](../desktop/voice.md)); one module instead of hundreds keeps the Limine configuration short.

### Change notification (`kernel/vfs/notify.c`)
inotify (`kernel/compatibility/linux/file/inotify/inotify.c`) rests on a generic watch layer in the VFS, in the style of Linux fsnotify. A watch is
attached to a vnode (`vfs_notify_watch_attach`); the vnodes with watches live in an AVL tree keyed by address, so an
operation on a vnode nobody watches costs one tree lookup (and none while no watch exists). `vfs_create`, `vfs_unlink`,
`vfs_rename`, `vfs_symlink`, `vfs_truncate` and `vfs_set_attributes` raise `CREATE`, `DELETE`, `MOVED_FROM`/`MOVED_TO` (one
cookie per rename), `MODIFY`, `ATTRIB`, `DELETE_SELF`, `MOVE_SELF` on the directory and the object, and the descriptor layer
raises `OPEN`, `ACCESS`, `MODIFY`, `CLOSE_WRITE` and `CLOSE_NOWRITE` (`fd.c`, `pread`/`pwrite`). Watches belong to a
listener (`notify_watch_operations_t`), so a second consumer such as fanotify needs no change in the filesystems; they work
on ramfs, ext4, FAT, exFAT and the cgroup2 filesystem alike. A removed vnode raises `DELETE_SELF` then `IGNORED` for its
watches. The listener side (queue merge, overflow, limits) is in [linux-abi.md](linux-abi.md#inotify).

### Dentry cache
Dentries live in a 512-bucket hash table keyed by (parent dentry, name), so repeated path walks skip the filesystem's
directory scan (a hash lookup in ramfs, disk reads in ext4 or FAT). They come from a slab cache; names up to 31 bytes
are stored inline. A dentry nobody references stays hashed on an LRU list, bounded at 1024 entries; the oldest ones
are freed first, which also drops their vnodes from the filesystems' node caches.

### Locking
The **VFS lock** (`kernel/vfs/vfs_lock.c`, a recursive sleeping mutex from `kernel/lib/locks/recursive_lock.c`) replaces
the kernel lock for the namespace: the dentry cache (every public `dentry_*` call takes it), path walks, the mount
table, change notification and the inotify queues, each process's cwd (`chdir` writes it, the path resolver and `getcwd`
copy it under the lock) and the ramfs. A filesystem chooses the lock of its operations with `lock_free` in its
`vnode_ops_t`, and every call into a table goes through `vfs_operation_begin`/`vfs_operation_end`:
- `lock_free` tables (ramfs files, directories, symlinks, sockets and boot modules) run under the VFS lock. The ramfs
  helpers for kernel code (`ramfs_mkdir`, `ramfs_create_node`, `ramfs_remove`, ...) take it themselves, and an open
  ramfs file gets the `lock_free` file operations, so its reads, writes and `lseek` move the shared position under the
  VFS lock (Linux `f_pos_lock`), without the kernel lock.
- A driver's table may be `lock_free` too once the driver locks its own state: evdev (`/dev/input/event*`, a
  spinlock per device that its interrupt handlers share). Its `open`, `read`, `poll` and `release` then run under
  the VFS lock, its `ioctl` under no lock at all, so the ioctl copies to user memory freely.
- A table with `locks_itself` takes no lock in `vfs_operation_begin`: every operation takes the subsystem's own locks,
  and an open file gets operations that keep the shared position with the file's position lock (Linux `f_pos_lock`).
  `/proc/<pid>` is the first: a node holds its process by a reference (Linux `get_pid_task`), the generated files and
  the writes run under the process lock, `exe` is copied under the process lock and `cwd` under the VFS lock.
- Every other table (ext4, FAT, exFAT, NTFS, the fixed procfs files, sysfs, cgroup2, other device nodes) still runs under the kernel lock.
  Their namespace operations (`lookup`, `create`, `unlink`, `rename`, `symlink`, `readdir`, `follow`, `readlink`) are
  called inside a path walk, so they hold the VFS lock as well; their content operations (`read`, `write`, `open`,
  `ioctl`, `poll`, `page`) hold only the kernel lock.

So every file and filesystem system call, `mount` and `umount2` included, runs without the kernel lock and leaves the choice
to `vfs_operation_begin` (the list is in [scheduler.md](scheduler.md#lock-free-system-calls)). Calls on a descriptor
hold the open file by a reference. `chmod` and `chown` hold the vnode's operation lock across the permission check and
the change, so two of them never lose an update. Page-cache write-back writes each dirty page under its own vnode's
operation lock, so `sync` needs no lock of its own. `getdents64` keeps the directory cursor under the open file's
position lock while it copies records out (Linux `f_pos_lock`).

Lock order: address-space lock, network lock, VFS lock, kernel lock (dropped on every sleep, so it may come anywhere),
then volume locks. So under the VFS lock a filesystem may take the kernel lock and its volume lock, but never an
address-space lock or the network lock, and nothing copies user memory under it (the syscall layer works in kernel
buffers). Content operations of procfs (`/proc/<pid>/maps` takes the address-space lock, `/proc/net/route` the network
lock) are why they stay outside the VFS lock. The lock serializes the namespace on one CPU at a time; a read-mostly
path walk is ticket VFS-LOCK in [backlog.md](../backlog.md).

### Filesystem helpers
- **Node hash** (`node_hash.c`): ext4, FAT, exFAT and NTFS find their in-memory nodes by inode number (or entry
  position) in a chained hash table with Fibonacci hashing. It doubles when it holds more than two nodes per bucket
  and halves when fewer than one per eight buckets are used (checked on insert, so removing during a walk is safe).
  It holds only nodes that are referenced; the dentry LRU above decides which unused nodes go.
- **Cluster run cache** (`cluster_cache.c`): FAT and exFAT keep the last 8 runs of contiguous clusters per file
  (least recently used run replaced), so reading or seeking in a long chain walks the FAT once, not once per cluster.
- `kernel/lib`: `byte_order.h` (little- and big-endian reads and writes), `memory.h` (`rep movsb`/`rep stosq` copy and
  fill), `unicode.c` (UTF-8 to UTF-16 and back, used by FAT long names, exFAT and NTFS), `crc32.c` (CRC-32, and
  CRC-32C with the SSE4.2 `crc32` instruction when the CPU has it, else a table).
- The syscall layer copies user memory in 64 KiB chunks outside every filesystem lock, so a `read` into a mapping of a
  file on the same volume faults the page in without deadlocking (B14).

- **Negative dentries** remember that a name does not exist (a `PATH` search, a missing config file), except in
  case-insensitive directories (`VNODE_FLAG_CASE_INSENSITIVE`: FAT, exFAT, NTFS), where another spelling of the
  name could be created and a negative entry would hide it.
- `create`, `symlink` and `mkdir` replace a negative entry with the new one. `unlink` and `rmdir` drop the name's
  dentries (and the children of a removed directory); `rename` moves the source dentry and drops the target's.
  An open file keeps its dentry, so `/proc/self/fd/N` follows renames and shows `(deleted)` after an unlink.
- Every vnode lists its dentries (aliases), so a case-insensitive directory can drop all spellings of a removed file.
- A lookup that sleeps in the filesystem while an `unlink` or `rename` runs does not insert its result (generation
  number), and a lookup that finds the name was added meanwhile uses the existing dentry.
- The kernel lock protects the cache: lookups that sleep drop it, so every scan restarts after a dentry is freed.

### Advisory file locks
`flock`, POSIX record locks and OFD locks are kept above the VFS, keyed by vnode identity, so they work the same on
every filesystem ([linux-abi.md](linux-abi.md#file-locks)). An open file holds a vnode reference, which keeps that
identity stable; no filesystem needs a lock operation. The lock table has its own sleeping lock, not the VFS lock.

### sysfs
`/sys` is a ramfs directory with Linux paths and formats, built by the driver model
([drivers/driver-model.md](../drivers/driver-model.md)) through `sysfs.c`:
- `sysfs_attribute_add`: an attribute file whose `show` runs at read time into a one-page buffer (Linux sysfs
  semantics) and whose `store` parses a write; `open(O_TRUNC)` is accepted. A removed object's open files read `ENODEV`
  (`sysfs_bindings_detach`).
- `sysfs_link_add`: a symlink written relative to its directory, as Linux writes them (`../../../bus/pci/drivers/e1000`).
- `sysfs_directory`, `sysfs_remove`: paths below `/sys`, recursive removal on hot-unplug (`ramfs_remove`).

Contents: `/sys/devices` (PCI tree, `virtual/`, `LNXSYSTM:00`, `system/cpu`), `/sys/bus/{pci,virtio,usb,acpi,cpu}/{devices,drivers}`,
`/sys/class/{drm,net,block,sound,mem,input}`, `/sys/block`, `/sys/dev/{char,block}`, `/sys/power`, `/sys/kernel/uevent_seqnum`.
Every device directory has a `uevent` file (read: its variables; write: a synthetic event). PCI functions have
`vendor`, `device`, `subsystem_vendor`, `subsystem_device`, `revision`, `class`, `config` and `resource`.
Disks in `/sys/block/<disk>` have `size`, `ro`, `removable` (the SCSI RMB bit of a USB disk, else 0) and `model` (ATA IDENTIFY,
NVMe Identify Controller MN, SCSI INQUIRY vendor and product; empty for virtio-blk). Linux keeps `model` in the `device`
directory instead; ours points at the PCI function or USB interface, so the disk carries it. Partitions have `size`, `ro`,
`partition` and `start`.
`/sys/fs/cgroup` is a separate mount: the cgroup2 filesystem of `kernel/compatibility/linux/cgroup/cgroup_filesystem.c`
([linux-abi.md](linux-abi.md#cgroup-v2)).

## Block devices and partitions
`disk_mount_all()` (`disk_mount.c`) runs once after the storage drivers start. It first creates `/dev/<name>` block
nodes (`kernel/vfs/block_device/block_device_files.c`) for every disk and partition (`/dev/sda`, `/dev/sda1`, `/dev/nvme0n1p2`, `/dev/vda5`),
then probes every device without partitions: ext2/3/4, exFAT, NTFS, then FAT, and mounts the first match at
`/mnt/<device name>` (for example `[ext2] ext4 volume on nvme0n1p1`, `[exFAT] exFAT volume on nvme0n1p2`).

The block layer scans partition tables when a disk registers (`kernel/block/partition.c`, details in
[drivers/storage.md](../drivers/storage.md)): MBR with extended and logical partitions (numbered from 5, Linux style) and
GPT with CRC-checked header and entries, falling back to the backup header at the end of the disk when the primary is
damaged (`[part] nvme0n1: primary GPT damaged, using the backup header`). A disk whose sector 0 is a FAT, exFAT or NTFS boot
sector is treated as a whole-disk volume, not as an MBR.

The block nodes support `read`, `write` and the Linux ioctls `BLKGETSIZE64`, `BLKGETSIZE`, `BLKSSZGET`, `BLKPBSZGET`,
`BLKFLSBUF` (flushes the device cache) and `BLKRRPART` (rescan; `EBUSY` while a partition of the disk is mounted).
These are what `sgdisk`, `sfdisk`, `mkfs.*` and the installer need. `mount(2)` mounts such a node, and `root=PARTUUID=<guid>`
on the kernel command line makes a partition `/` ([installer.md](../desktop/installer.md)).
A mount holds a reference on its block device. When the disk is unplugged the mount stays, but every read and write
that needs the disk fails with `EIO`; cached pages can still be read. A disk plugged in later is a new device even when it
gets the same name, so the old mount never reaches it ([drivers/storage.md](../drivers/storage.md#removal-and-device-lifetime)).

The test-only ISO (`make iso-test`) gives init an `autostart` service that runs `/mnt/sda/ocarina-autostart`, an ELF file
or a `#!` script. `make test` steps 6, 9, 10, 12 and 13 use it to run their test programs (see [init.md](init.md) and
[testing.md](../testing.md)); the release ISO runs nothing from a disk.

## Durability and corrupt disks
- **Flush:** every disk driver implements `block_device_t.flush` (ATA `FLUSH CACHE`, AHCI `FLUSH CACHE EXT`, NVMe
  Flush when the controller reports a volatile write cache, virtio-blk `VIRTIO_BLK_T_FLUSH` when negotiated).
  `block_flush` on a partition flushes its disk.
- **Unlinked but open files** (orphans) keep their data until the last reference goes (open files, mappings, the
  cwd) on ext4 (on the ext4 orphan list, so a crash frees them at the next mount), FAT and exFAT. ramfs does the
  same. Each costs ext4 one extra transaction at unlink, as on Linux.
- **Shared file mappings:** `MAP_SHARED` mappings of ext4, FAT and exFAT files map page cache pages. `write` copies
  into cached pages and `read` copies newer data from shared-mapped pages, so file I/O and mappings agree. The CPU's
  dirty bit of a mapped page is handed to the page cache at `munmap`, exit and `msync`; dirty pages go to the disk at
  `msync(MS_SYNC)`, `fsync`, `sync`, and when the vnode is freed. `MS_ASYNC` only records the dirty pages (Linux
  writes them later with its flusher threads; there is no flusher here yet). Dirty pages are never reclaimed before
  they are written. Writes through a mapping that is still live are not seen by `fsync` until `msync` or `munmap`
  (Linux write-protects clean pages to catch them).
- **Shutdown and reboot:** `vfs_sync_all()` writes back every dirty page and syncs every mount. `reboot(2)` and
  power-off (PWR-2) call it first.
- **Volume state:** ext4 sets the journal's needs-recovery flag before its first commit and clears it on sync. FAT sets
  the dirty bit in `FAT[1]` before the first change and clears it on sync after flushing the data and the FAT; exFAT
  does the same with `VolumeDirty`. A volume that was not cleanly unmounted is reported at mount
  (`[FAT] sdb: volume was not cleanly unmounted, run fsck.fat`); exFAT then mounts read-only.
- **Corrupt volumes (FS-1):** every superblock or BPB field is range-checked before use; cluster chain and extent tree
  walks are bounded (a cycle cannot hang the kernel), every ext4 extent node is checked like Linux `ext4_ext_check`
  before use (magic, `max` within the node, entries within `max`, depth at most 5 and as expected, entries sorted,
  not overlapping and inside the volume; a bad inode root logs `bad extent tree root`), directory records are checked against their block, and I/O
  errors are passed up as `EIO`, never treated as end of data. A rejected volume logs `... rejected`. Corruption found
  while mounted makes the volume read-only with one log line (`... read-only`), like Linux `errors=remount-ro`. An ext4
  volume with a bad primary superblock is mounted read-only from the backup in group 1. Step 12 of `make test` mounts a
  disk of such volumes.
- Not done yet: FUA writes, a flusher that writes dirty data on a timer.

## ext2, ext3, ext4
Layouts follow the kernel's "ext4 Data Structures and Algorithms" documentation and jbd2's on-disk format.

- **Writable volumes:** only volumes with the `extents` feature are written; ext2 and ext3 mount read-only.
  Writable incompatible features: `filetype`, `recover`, `extents`, `64bit`, `flex_bg`, `csum_seed`, `largedir`.
  Writable read-only-compatible features: `sparse_super`, `large_file`, `huge_file`, `dir_nlink`, `extra_isize`,
  `metadata_csum`. Any other read-only-compatible feature (also `gdt_csum` without `metadata_csum`) gives a read-only
  mount; an unknown incompatible feature (`inline_data`, `encrypt`, `casefold`, ...) is rejected. A volume with the
  error flag (`s_state` bit 2) mounts read-only.
- **Operations:** create (files, directories, fast and block symlinks), write, append, truncate (shrink and grow),
  unlink, rmdir, rename (across directories, over an existing file or empty directory, `..` and link counts fixed),
  sync. Files that still use indirect block maps can be read and unlinked but not written (`EROFS`). Writes and
  truncates past the largest file the block size allows (Linux `ext4_max_size`, 16 TiB at 4 KiB) fail with `EFBIG`.
- **Sector sizes:** 512-byte and 4 KiB-sector (4Kn) disks; the superblock is read in whole sectors.
- **Checksums (`metadata_csum`, crc32c):** superblock, group descriptors, both bitmaps, inodes, extent blocks, directory
  block tails and the xattr block are written with correct checksums (host `e2fsck -fn` is clean after step 12).
- **Journal (ordered mode, group commit):** operations run one at a time under the per-volume sleep lock and join the
  running transaction: changed metadata blocks are kept in memory in a hash table by block number. File data goes to
  its home blocks before the metadata that points at it is committed. A transaction commits (descriptor blocks with
  the escaped block copies, flush, commit block, flush, then the home locations, sorted by block number so up to 16
  neighbouring blocks share one request) when it reaches 4 MiB of metadata,
  when an operation freed blocks (they must not be reused for data before the free is durable), on `fsync`/`sync`,
  or when the commit thread's 5 s timer runs out (jbd2's `kjournald2`; the thread sleeps on a wait queue while no
  volume has a pending transaction). Committed transactions stay in the journal until blocks are freed, the journal
  is nearly full, or sync runs; then the journal is marked empty after a flush (emptying replaces revoke records).
  `/proc/fs/jbd2/<device>-<journal inode>/info` counts the commits. Committed metadata blocks stay in an LRU cache
  (hash by block number, at most 8 MiB and 1/64 of RAM per volume, filled only by use) for later reads; freed blocks leave it, and it is emptied after a journal replay. The first change an operation makes to a block
  saves its old contents, so an operation that fails is undone alone (its blocks get their old contents back, blocks
  it added are dropped) and every inode it touched is reloaded from disk; earlier operations stay in the transaction.
- **Truncate and delete:** blocks are freed from the end of the file in batches that fit one transaction; the inode is
  on the orphan list (`s_last_orphan`) from the first batch until the last, so a crash in between finishes the
  truncate or delete at the next mount. Each batch leaves a valid extent tree, so a 40 GiB sparse file is removed
  in many small transactions.
- **Replay:** at mount, a journal that needs recovery is replayed with jbd2's scan, revoke and replay passes (64-bit
  and checksum v2/v3 tag layouts; checksums are not verified during replay). A read-only mount reads without replay
  and says so.
- **Directories (htree):** lookups in an indexed directory hash the name (legacy, half-MD4 or TEA, signed or unsigned
  characters, with the superblock's seed, as Linux `ext4fs_dirhash`) and read only the index path and the leaf it
  points at (two leaves when a hash collision continues). Inserts keep the index: a full leaf is split at half its
  size by hash (heap sort), a full index block is split into its parent, and a full root adds a level (three levels
  with `largedir`); index blocks carry the dx checksum. A one-block directory that fills up becomes indexed when the
  volume has `dir_index`. Only an index this driver cannot follow is converted to a plain directory. `.` and `..` are
  always found in the first block.
- **Extents:** new blocks merge with a touching extent; the tree grows from depth 0 to depth 1 (an append starts a new
  leaf, other inserts split the leaf in half), so files written here hold at most 4 leaves (about 1360 extents at
  4 KiB). Deeper trees stay readable and can be truncated. Preallocated extents are zeroed on first write.
- **Allocation:** the group descriptor table is kept in memory (read at mount and after replay, updated after each
  commit). A write allocates a whole hole as one run: first fit from the block after the previous one (else from the
  start of the inode's group), taking as many free blocks in a row as wanted, found with 64-bit word scans of the
  bitmap; the run becomes one extent (binary search in extent nodes). Free counts are kept current. Groups that `mkfs.ext4` left uninitialised (`BLOCK_UNINIT`, `INODE_UNINIT`) are
  initialised on first use as Linux `ext4_init_block_bitmap` and `__ext4_new_inode` do: the block bitmap is built from
  the group's superblock backup, descriptor blocks and its own bitmaps and inode table, the inode bitmap starts empty,
  the flag is cleared and both bitmap checksums are written. A fresh volume fills to the last block and inode.
- Full blocks are written straight from the caller's buffer, a whole mapped run per request; a partial block in a run
  allocated by the same write is zero-filled, never read. Writes go in 128 KiB pieces, one operation each.
- New nodes get the creator's fsuid and fsgid (or a set-group-ID parent's group) and `chmod`/`chown` write the inode at once through `set_attributes`; FAT, exFAT and NTFS files are root's with mode `0755` (`0555` read-only). See [kernel-hardening.md](kernel-hardening.md#file-permissions-sec-9).

## FAT16, FAT32 (read and write)
Layouts follow Microsoft's FAT specification (fatgen103). The FAT type comes from the cluster count, as the spec
says (`< 4085` is FAT12, which is not supported, and `< 65525` is FAT16).

- Long file names (VFAT): read with checksum validation, written for every new file as UTF-16 (UTF-8 in the VFS).
  The 8.3 alias is `BASE~1.EXT` to `BASE~4.EXT`, then a hashed `BAxxxx~N.EXT` like Windows, one directory pass per
  candidate round. Short names honour the lowercase flags (NT byte 12). Lookup ignores case.
- Read, write (the chain grows on demand; growing a file by write or truncate zeroes the gap, only new directory
  clusters are zeroed on allocation), truncate, create files and directories (with `.`
  and `..`), unlink, rmdir, rename (same or another directory, over an existing file or empty directory; a moved
  directory gets its `..` entry rewritten). Rename over an existing name rewrites the target's short entry in one
  sector write, so the name never disappears (atomic save with write-then-rename works).
- FSInfo (FAT32) is read at mount for the free count and next-free hint and written back on sync.
- Inode numbers (`st_ino`, `d_ino`) come from the position of the file's directory entry, as Linux `vfat` does, so
  they stay the same while the file is not renamed.
- One FAT sector is cached and written back to every FAT copy when the next sector is needed and at the end of each
  change. Contiguous clusters are read and written in one request. Writes reach the device as data, then FAT, then
  directory entry.
- Every operation holds the per-volume sleep lock; caller memory is copied through a 64 KiB buffer outside it.
- Not done: timestamps (new entries get zero times), FAT12, `uid=`/`gid=`/`umask=` mount options (FS-2).

## exFAT (read and write)
Layouts follow Microsoft's "exFAT file system specification".

- Main and backup boot region checksums; the backup is used when the main region is damaged. The allocation bitmap
  is kept in memory (free clusters found with 64-bit word scans from a hint; changed bitmap sectors are written back
  at the end of each change) and the up-case table (case-insensitive names) is loaded at mount; names are UTF-16 on
  disk and UTF-8 in the VFS.
- Directory entry sets (File + Stream Extension + File Name) are checked and written with the set checksum and the
  name hash. Contiguous (NoFatChain) files get real FAT entries before they grow somewhere non-adjacent.
- Create, write, truncate, unlink, rmdir, rename (the new set is written before the old one is deleted), timestamps
  in UTC, sync. One FAT sector is cached and written back at the end of each change.
- A cluster that is already free in the bitmap while a chain is freed means a corrupt (for example cyclic) chain.
- `VolumeDirty` is set before the first change and cleared on sync after a flush. A volume that was left dirty mounts
  read-only.

## NTFS (read-only)
Layouts follow the Linux-NTFS project's documentation and ntfs-3g's `layout.h`. Meant for Windows game libraries on
a dual-boot disk.

- Boot sector geometry checks (a sectors-per-cluster byte n above 0x80 means 2^(256 - n) sectors; like Linux ntfs3
  only 0xF4 to 0xFF, at most 4096 sectors, are accepted, so a crafted byte cannot cause an oversized shift), MFT mapped
  through its own runlist, update-sequence fixups on every multi-sector
  record, `$ATTRIBUTE_LIST` with extension records, resident and non-resident `$DATA` (runlists, sparse runs, bytes
  past the initialized size read as zeros).
- Directories: `$INDEX_ROOT` plus `$INDEX_ALLOCATION` B+ trees, searched with `$UpCase` collation (case-insensitive
  lookups); readdir hides DOS 8.3 aliases and the `$` metadata files.
- Each node keeps its `$DATA` runlist and its directory's index root (and the last index block read), so reads and
  lookups do not parse the MFT record again.
- Compressed and encrypted files are listed but reads return `EIO` (one log line). Every write returns `EROFS`.

## Missing
| Item | Plan |
|------|------|
| Persistent root | done for `root=PARTUUID=` ([installer.md](../desktop/installer.md)); `/` stays ramfs when the command line has no `root=`; `umount2` works for disk volumes ([installer.md](../desktop/installer.md#umount22)), no `pivot_root` (SEC-12) |
| NTFS write, compressed files | not planned before the game layer needs them |
| Flush at shutdown | PWR-2 adds `reboot(2)` and power-off; they must call `vfs_sync_all()` first |
| Writeback flusher | a kernel thread that writes dirty mapped pages on a timer (the ext4 journal already commits on one) |

## Volume statistics and space calls
`statfs` and `fstatfs` fill `struct statfs` from `vfs_statistics` (`vnode_ops.statistics`, set on every vnode table of a
volume filesystem): ext4 reads the superblock counts as the running transaction left them and subtracts the blocks
reserved for root from `f_bavail`, FAT counts free clusters (the FSInfo value, else one pass over the FAT whose result
the allocator keeps current), exFAT counts the zero bits of the allocation bitmap, NTFS reports the size and no free
space (read-only), ramfs and the nodes of the boot tree report RAM (`f_type` = `RAMFS_MAGIC`). Descriptors without a volume
(pipes, sockets, eventfd) report the anonymous inode filesystem. `sendfile` and `copy_file_range` move data through a
64 KiB kernel buffer (no splice or reflink; a short write returns the unsent bytes to the input). `fallocate` grows the
file size and zeroes holes (`PUNCH_HOLE | KEEP_SIZE`, `ZERO_RANGE`) but reserves no space, so a later write can still fail
with `ENOSPC`; `posix_fadvise`, `readahead` and `sync_file_range` check their arguments, the last one syncs the file.
