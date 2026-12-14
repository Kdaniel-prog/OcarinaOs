/* kernel/linux/filesystem_information.h — statfs, fstatfs, /proc/self/mountinfo and /proc/mounts; see docs/linux-abi.md ("statfs and mounts"). */
#pragma once
#include "../../kernel/vfs/vfs.h"

/* Adds mountinfo to /proc/self and mounts to /proc. */
void linux_filesystem_information_initialize(vnode_t *proc_directory);
