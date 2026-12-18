#pragma once
#include "vfs/vfs.h"
#include "block/block.h"
/* Mounts every block device that holds a known filesystem at /mnt/<device name>; see docs/kernel/filesystems.md. */
void disk_mount_all(void);
/* A non-NULL parent requests creation of the automount directory named after the device. */
int disk_mount_at(block_device_t *device, const char *path, vnode_t *parent);
/* umount(2) of a mounted volume: writes it back, frees it and lets the partition table be read again. */
int disk_unmount(const char *path);
