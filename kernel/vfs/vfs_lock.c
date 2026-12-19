/* kernel/vfs/vfs_lock.c — the VFS lock (see docs/kernel/filesystems.md, "Locking"). */
#include "vfs_lock.h"
#include "lib/locks/recursive_lock.h"

static recursive_lock_t vfs_mutex = RECURSIVE_LOCK_INITIALIZER;

void vfs_lock_acquire(void) { recursive_lock_acquire(&vfs_mutex); }
void vfs_lock_release(void) { recursive_lock_release(&vfs_mutex); }
