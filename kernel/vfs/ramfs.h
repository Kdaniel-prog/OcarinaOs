#pragma once
#include "vfs.h"
/* In-memory filesystem used for "/" (see docs/filesystems.md). */

void      ramfs_init(void);
vnode_t  *ramfs_root(void);

vnode_t  *ramfs_mkdir(vnode_t *parent_dir, const char *name);

/* Regular file seeded with a copy of data. */
vnode_t  *ramfs_create_file(vnode_t *parent_dir, const char *name,
                             const char *data, uint32_t size);

/* Device or special node whose operations are provided by the caller (devfs, procfs). */
vnode_t  *ramfs_create_node(vnode_t *parent_dir, const char *name,
                              uint16_t type, vnode_ops_t *ops, void *private_data);

/* Read-only file backed by an external buffer that stays alive (Limine modules); not copied. */
vnode_t  *ramfs_create_bigfile(vnode_t *parent_dir, const char *name,
                               const void *data, uint64_t size);

/* Writable regular file with no directory entry (memfd_create, shared anonymous mappings). */
vnode_t  *ramfs_create_anonymous_file(void);
