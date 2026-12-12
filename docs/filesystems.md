# Filesystems (phase H5)

All files go through the VFS in `kernel/vfs/`. Linux, NT and Mach syscalls and the IPC bridge use the same vnodes.
Disk filesystems sit on the block layer (`block_device_find`, `block_read`, `block_write`, see
[drivers/storage.md](drivers/storage.md)).

## VFS
| Piece | Role |
|-------|------|
| `vnode_t` + `vnode_ops_t` (`vfs.h`) | One node per file: type (`VFS_TYPE_REG/DIR/LNK/CHR/BLK/FIFO/SOCK`), size, mode, owner, and `read`, `write`, `lookup`, `readdir`, `create`, `unlink`, `truncate`, `readlink`, `page`, `read_page`, `ioctl` operations. A missing operation means "not supported". `read_page` hands out a file page for read-only sharing by private mappings: ramfs pages, boot-module pages, or the page cache (`page_cache.c`) for ext4 and FAT ([memory.md](memory.md#user-memory-copy-on-write-and-the-page-cache)). |
| Mount table | `vfs_mount(path, root)` covers a directory. Path walks cross mount points. |
| Path walk (`vfs_lookup`, `vfs_lookup_no_follow`, `vfs_lookup_parent`) | Handles `.`, `..` and symlinks (at most 40 per walk, then `VFS_ERROR_LOOP`). |

| Filesystem | Where | Contents |
|------------|-------|----------|
| ramfs (`ramfs.c`) | `/` | In-memory tree. Limine modules show up as read-only `/boot/<name>` files without a copy. Also anonymous files for `memfd_create` and shared anonymous mappings. |
| devfs (`devfs.c`) | `/dev` | `null`, `zero`, `serial`, `clipboard`, `fb0`, `input/event{0,1}`, `shm`. Drivers add their own nodes: `input/event2+` per HID device ([drivers/input.md](drivers/input.md)), `snd/*` ([drivers/audio.md](drivers/audio.md)), `dri/*` |
| procfs (`procfs.c`) | `/proc` | `version`, `meminfo`, `memory_tags` ([memory.md](memory.md)), `self/status`. The Linux personality answers `/proc/self/{exe,cwd,fd/N}` links itself. |
| ext2/3/4 (`ext2.c`) | `/mnt/<disk>` | read-only |
| FAT16/FAT32 (`fat.c`) | `/mnt/<disk>` | read and write |

## Disk mounting
`disk_mount_all()` (`disk_mount.c`) runs once after the storage drivers start. It probes `sda`..`sdh` and
`vda`..`vdh`, tries ext2 first and FAT second, and mounts the first match at `/mnt/<device name>` (for example
`[ext2] ext4 volume on sda (read-only)`, `[FAT] FAT32 volume on sdb`). The filesystem must start at sector 0 of the
disk, because partition tables (MBR, GPT) are not read yet. NVMe namespaces are not probed yet.

If `/mnt/sda/ocarina-autostart` exists, `kmain` starts it as a Linux program after the built-in demos. It can be an
ELF file or a `#!` script. `make test` step 6 uses this to run busybox and the ABI test (see [testing.md](testing.md)).

## ext2, ext3, ext4 (read-only)
Layouts follow the kernel's "ext4 Data Structures and Algorithms" documentation.

- Superblock: magic `0xEF53`, any block size, revision 0 (128-byte inodes) and dynamic revision.
- Supported incompatible features: `filetype`, `extents`, `64bit` (64-byte group descriptors), `flex_bg`,
  `csum_seed`, `largedir`, and `recover`. A journal that needs recovery is read without replay and prints a warning.
  A volume with any other incompatible feature (`inline_data`, `encrypt`, `casefold`, ...) is not mounted.
  Read-only-compatible features such as `metadata_csum` don't matter for reading, and checksums are not verified.
- File data: extent trees of any depth, plus classic direct, single, double and triple indirect blocks. Holes and
  uninitialized extents read as zeros.
- Directories: linear scan of `ext4_dir_entry_2` records. HTree directories are read the same way, because their
  index blocks look like empty entries to a linear reader.
- Symlinks: fast symlinks (target kept in `i_block`, under 60 bytes) and symlinks stored in data blocks.
- Every vnode stays cached once it is looked up (64 hash buckets). The cache never shrinks.
- The VFS sees mode, uid, gid and size. Timestamps are not exposed yet.

## FAT16, FAT32 (read and write)
Layouts follow Microsoft's FAT specification (fatgen103). The FAT type comes from the cluster count, as the spec
says (`< 4085` is FAT12, which is not supported, and `< 65525` is FAT16).

- Long file names (VFAT): read with checksum validation, written for every new file. The 8.3 alias is
  `BASE~N.EXT`. Short names honour the lowercase flags (NT byte 12). Lookup ignores case.
- Read, write (the cluster chain grows on demand, and new clusters are zeroed), truncate (frees the tail of the chain),
  create files and directories (with `.` and `..`), unlink files and empty directories. Directories grow when no free
  slot run is left. Every FAT copy is updated.
- Not done: rename, timestamps (new entries get zero times), the FSInfo free-cluster hint (it is neither read nor
  updated, so the free-cluster search scans the FAT), FAT12, exFAT.
- Block I/O is synchronous and single-threaded, like the block layer's shared bounce buffer.

## Missing
| Item | Plan |
|------|------|
| ext4 write | journal-less writes first (bitmaps, extents), then jbd2 |
| exFAT | read support. Test images can be made with `mkfs.exfat`, but filling them needs a mount or a host tool. |
| NTFS | read support for Windows game libraries |
| Partition tables | MBR and GPT scanning, mounting each partition as `/mnt/sda1`, ... |
| Page cache | file data is read from the device on every access |
