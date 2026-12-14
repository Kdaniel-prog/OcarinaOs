#pragma once
#include "vfs.h"
/* In-memory filesystem for "/"; kernel-side creators return borrowed pointers, valid while the node is linked. */

void      ramfs_init(void);
vnode_t  *ramfs_root(void);

vnode_t  *ramfs_mkdir(vnode_t *parent_dir, const char *name);

/* Regular file seeded with a copy of data. */
vnode_t  *ramfs_create_file(vnode_t *parent_dir, const char *name,
                             const char *data, uint32_t size);

/* Child of a ramfs directory named name, borrowed; NULL when there is none. */
vnode_t  *ramfs_child(vnode_t *parent_dir, const char *name);
int       ramfs_create_symlink(vnode_t *parent_dir, const char *name, const char *target);
/* Kernel-side unlink of name and, for a directory, of everything below it (sysfs and devfs hot-unplug). */
int       ramfs_remove(vnode_t *parent_dir, const char *name);

/* Node with caller-provided operations (devfs, procfs); their release frees it once unlinked and unreferenced. */
vnode_t  *ramfs_create_node(vnode_t *parent_dir, const char *name,
                              uint16_t type, vnode_ops_t *ops, void *private_data);

/* Read-only file backed by an external buffer that stays alive (Limine modules); not copied. */
vnode_t  *ramfs_create_bigfile(vnode_t *parent_dir, const char *name,
                               const void *data, uint64_t size);

/* Writable regular file with no directory entry (memfd_create, shared anonymous mappings), with a reference. */
vnode_t  *ramfs_create_anonymous_file(void);
