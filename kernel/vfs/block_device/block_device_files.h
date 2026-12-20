#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* Block device nodes in /dev (see docs/kernel/filesystems.md). */

/* Creates /dev/<name> for every registered block device that has no node yet. */
void block_device_files_create(void);
void block_device_file_add(block_device_t *device);
void block_device_file_remove(block_device_t *device);

/* The block device behind a /dev node with a reference (block_device_release it), or NULL when the vnode is not one or its device is gone. */
block_device_t *block_device_file_device(const vnode_t *vnode);
