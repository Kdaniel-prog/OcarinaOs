/* kernel/compatibility/linux/system/log/kmsg.h — /dev/kmsg and syslog(2) over the kernel log (see docs/kernel/logging.md). */
#pragma once
#include "vfs/vfs.h"

/* Creates the /dev/kmsg character device (1:11) in the devfs directory. */
void kmsg_device_create(vnode_t *device_directory);
