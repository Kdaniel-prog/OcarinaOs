#pragma once
#include "vfs.h"

/* Mount devfs at /dev and register all devices.
   Must be called after vfs_init() and ramfs_init(). */
void devfs_init(vnode_t *dev_dir);
