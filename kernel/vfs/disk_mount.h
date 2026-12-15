#pragma once
#include "vfs.h"
#include "block/block.h"
/* Mounts every block device that holds a known filesystem at /mnt/<device name>; see docs/filesystems.md. */
void disk_mount_all(void);
/* The root of the filesystem a block device holds (ext2/3/4, exFAT, NTFS or FAT), or NULL when none is recognised. */
vnode_t *disk_mount_probe(block_device_t *device);
