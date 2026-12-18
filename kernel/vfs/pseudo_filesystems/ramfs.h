#pragma once
#include "vfs/vfs.h"
/* In-memory filesystem for "/"; kernel-side creators return borrowed pointers, valid while the node is linked. */

void      ramfs_init(void);
vnode_t  *ramfs_root(void);
/* statfs numbers of the boot ramfs: memory is its only limit. */
int       ramfs_statistics(vnode_t *vnode, vfs_statistics_t *out);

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

/* Fixed group IDs of device nodes, the same in every OcarinaOs install (docs/kernel/kernel-hardening.md, "Device nodes"). */
#define DEVICE_GROUP_AUDIO   29
#define DEVICE_GROUP_VIDEO   44
#define DEVICE_GROUP_TTY     5
#define DEVICE_GROUP_INPUT   101
#define DEVICE_GROUP_RENDER  102
#define DEVICE_GROUP_MODE    0660
#define DEVICE_WORLD_MODE    0666
/* Sets a kernel-created node's mode bits and group (owner root); returns node, NULL stays NULL. */
vnode_t  *ramfs_set_access(vnode_t *node, uint16_t permissions, uint32_t gid);
/* Read-only file backed by an external buffer that stays alive (Limine modules); not copied. */
vnode_t  *ramfs_create_bigfile(vnode_t *parent_dir, const char *name,
                               const void *data, uint64_t size);

/* Writable regular file with no directory entry (memfd_create, shared anonymous mappings), with a reference. */
vnode_t  *ramfs_create_anonymous_file(void);
