/* kernel/compatibility/linux/file/filesystem/filesystem_information.h — the mount flags of statfs, /proc/self/mountinfo and /proc/mounts; see docs/kernel/linux-abi.md ("statfs and mounts"). */
#pragma once
#include "vfs/vfs.h"

/* The ST_* flags statfs reports for mount (0 without one): nosuid, nodev and noexec on cgroup2, relatime. */
int64_t linux_mount_flags(const mount_t *mount);
int64_t linux_mountinfo_read(void *buffer, uint64_t offset, uint64_t length);
void linux_filesystem_information_initialize(vnode_t *proc_directory);
