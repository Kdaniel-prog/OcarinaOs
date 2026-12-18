/* kernel/compatibility/linux/process/proc/process_files.h — Linux /proc files about processes and memory policy (see docs/kernel/linux-abi.md). */
#pragma once
#include "vfs/vfs.h"

/* Adds the files to the /proc tree that procfs_init built. */
void linux_process_files_initialize(vnode_t *proc_directory);
