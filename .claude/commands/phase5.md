Start or continue Phase 5: VFS layer, IPC Bridge, ramfs, devfs, procfs for OcarinaOs.

Read the current state first:
- kernel/linux/syscalls.c (open/openat return -ENOENT — need real VFS)
- kernel/linux/fd.c/h (fd table exists, needs VFS node backing)
- kernel/windows/nt_syscalls.c (NtCreateFile stub if present)
- kernel/vfs/ (check if VFS layer already started)

Phase 5 implementation plan (do in order, skip already-done steps):

## Step 1: VFS Core
Create `kernel/vfs/vfs.h` and `kernel/vfs/vfs.c`:
- `vnode_t` — abstract file node (ops table: read, write, open, close, stat)
- `mount_t` — mount table
- `vfs_open(path)`, `vfs_read()`, `vfs_write()`, `vfs_close()`
- Wire `sys_open`/`sys_openat` to `vfs_open` instead of returning -ENOENT

## Step 2: ramfs
Create `kernel/vfs/ramfs.c`:
- In-memory filesystem backed by pages, mounted at `/`
- Seed: /dev, /proc directories

## Step 3: devfs
Create `kernel/vfs/devfs.c`, mounted at `/dev`:
- `/dev/null` — reads return 0, writes discard
- `/dev/zero` — reads return 0x00 bytes
- `/dev/serial` — writes go to serial_putc (maps to fd 1/2)

## Step 4: procfs
Create `kernel/vfs/procfs.c`, mounted at `/proc`:
- `/proc/version` — returns kernel version string
- `/proc/self/maps` — stub (empty for now)
- `/proc/self/status` — pid, ppid, state

## Step 5: IPC Bridge
Create `kernel/ipc/ipc_bridge.c`:
- `ipc_fd_to_handle(fd)` — converts Linux fd to NT HANDLE
- `ipc_handle_to_fd(handle)` — converts NT HANDLE to Linux fd
- Shared file objects accessible from both personalities

## Step 6: Wire NtCreateFile
In `kernel/windows/nt_syscalls.c`:
- Implement `NtCreateFile` to call `vfs_open`
- Implement `NtReadFile` to call `vfs_read`

Update Makefile with new source files.
Update README.md phase table when done.
Build and test with /test.
