#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* exFAT read and write (allocation bitmap, up-case table, entry-set checksums); see docs/kernel/filesystems.md. */

/* Returns the root vnode, or NULL when the device holds no valid exFAT volume. */
vnode_t *exfat_mount(block_device_t *device);
