/* kernel/linux/system_statistics.h — /proc/stat and /proc/uptime (see docs/linux-abi.md, "proc"). */
#pragma once
#include "../../kernel/vfs/vfs.h"

void system_statistics_initialize(vnode_t *proc_directory);
