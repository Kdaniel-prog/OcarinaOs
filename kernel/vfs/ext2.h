#pragma once
#include "vfs.h"
#include "block/block.h"
/* Read-only ext2/ext3/ext4 (extents, 64-bit, flex_bg); see docs/filesystems.md. */

/* Returns the root vnode, or NULL when the device holds no supported ext2/3/4 filesystem. */
vnode_t *ext2_mount(block_device_t *device);
