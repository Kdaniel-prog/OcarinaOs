/* kernel/compatibility/linux/synchronization/ntsync/ntsync.h — the /dev/ntsync misc device (Linux drivers/misc/ntsync.c ABI); see docs/kernel/linux-abi.md ("ntsync"). */
#pragma once
#include "vfs/vfs.h"

/* Creates /dev/ntsync (misc major 10, mode 0666) in the devfs directory. */
void ntsync_create_device_node(vnode_t *device_directory);
