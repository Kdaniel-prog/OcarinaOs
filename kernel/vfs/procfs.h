#pragma once
#include "vfs.h"

/* Mount procfs under /proc.
   Must be called after vfs_init() and ramfs_init(). */
void procfs_init(vnode_t *proc_dir);

/* Creates /proc/<directory>/<name> (directory is slash-separated; missing directories are made); NULL on failure. */
vnode_t *procfs_create_file(const char *directory, const char *name, vnode_ops_t *ops, void *private_data);
