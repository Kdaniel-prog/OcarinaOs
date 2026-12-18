#pragma once
#include "vfs/vfs.h"

/* Mount procfs under /proc.
   Must be called after vfs_init() and ramfs_init(). */
void procfs_init(vnode_t *proc_dir);

/* Creates /proc/<directory>/<name> (directory is slash-separated; missing directories are made); NULL on failure. */
vnode_t *procfs_create_file(const char *directory, const char *name, vnode_ops_t *ops, void *private_data);
/* Removes /proc/<directory>/<name> and everything below it (a volume's files at umount). */
void     procfs_remove(const char *directory, const char *name);
