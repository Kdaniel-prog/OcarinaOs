#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* FAT16/FAT32 with long file names, read and write; see docs/kernel/filesystems.md. */

/* Returns the root vnode, or NULL when the device holds no FAT16/FAT32 filesystem. */
vnode_t *fat_mount(block_device_t *device);
