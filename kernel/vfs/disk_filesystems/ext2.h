#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* ext2/ext3 read-only, ext4 read and write with a jbd2 journal (extents, 64-bit, flex_bg, metadata_csum); see docs/kernel/filesystems.md. */

/* Returns the root vnode, or NULL when the device holds no supported ext2/3/4 filesystem. */
vnode_t *ext2_mount(block_device_t *device);
