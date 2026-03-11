Start Phase 5: IPC Bridge, VFS, and Driver Model for OcarinaOs.

Read the current state first:
- kernel/linux/syscalls.c (current open/openat return -ENOENT — need real VFS)
- kernel/linux/fd.c/h (fd table exists, needs VFS node backing)
- kernel/windows/nt_syscalls.c (NtCreateFile stub if present)

Phase 5 implementation plan (do in order):

## Step 1: VFS Core
Create `kernel/vfs/vfs.h` and `kernel/vfs/vfs.c`:
- `vnode_t` — abstract file node (ops table: read, write, open, close, stat)
- `mount_t` — mount table entry
- `vfs_open(path)`, `vfs_read()`, `vfs_write()`, `vfs_close()`
- Wire `sys_open`/`sys_openat` to `vfs_open` instead of returning -ENOENT

## Step 2: initramfs / ramfs
Create `kernel/vfs/ramfs.c`:
- Simple in-memory filesystem backed by pages
- Mount at `/`
- Allow creating files from kernel (to seed /dev/null, /proc/version etc.)

## Step 3: /dev pseudo-fs
Create `kernel/vfs/devfs.c`:
- `/dev/null` — reads return 0, writes discard
- `/dev/serial` — writes go to serial_putc
- `/dev/zero` — reads return 0x00 bytes

## Step 4: /proc pseudo-fs
Create `kernel/vfs/procfs.c`:
- `/proc/version` — returns uname string
- `/proc/self/maps` — stub (empty)

## Step 5: IPC Bridge
Create `kernel/ipc/ipc_bridge.c`:
- Map Linux fd numbers to NT HANDLE values for shared processes
- `ipc_fd_to_handle(fd)` and `ipc_handle_to_fd(handle)`

## Step 6: Wire NtCreateFile
In `kernel/windows/nt_syscalls.c`: implement NtCreateFile to call `vfs_open`

Update Makefile to include new source files.
Update README.md phase table when done.
