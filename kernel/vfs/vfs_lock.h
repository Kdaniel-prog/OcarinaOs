/* kernel/vfs/vfs_lock.h — the VFS lock: dentry cache, mounts, path walks and ramfs, instead of the kernel lock (see docs/kernel/filesystems.md, "Locking"). */
#pragma once

/* Recursive sleeping mutex; thread context only. Taken after an address-space lock and the network lock, before volume locks. */
void vfs_lock_acquire(void);
void vfs_lock_release(void);
