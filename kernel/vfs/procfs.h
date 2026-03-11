#pragma once
#include "vfs.h"

/* Mount procfs under /proc.
   Must be called after vfs_init() and ramfs_init(). */
void procfs_init(vnode_t *proc_dir);
