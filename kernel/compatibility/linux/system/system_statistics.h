/* kernel/compatibility/linux/system/system_statistics.h — /proc/stat and /proc/uptime (see docs/kernel/linux-abi.md, "proc"). */
#pragma once
#include "vfs/vfs.h"

void system_statistics_initialize(vnode_t *proc_directory);
