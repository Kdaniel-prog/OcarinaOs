#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* Read-only NTFS (MFT, runlists, $INDEX_ROOT/$INDEX_ALLOCATION B+ trees); see docs/kernel/filesystems.md. */

/* Returns the root vnode, or NULL when the device holds no valid NTFS volume. */
vnode_t *ntfs_mount(block_device_t *device);
