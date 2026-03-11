#pragma once
#include "vfs.h"

/* Maximum files/dirs in a single ramfs directory */
#define RAMFS_DIR_MAX   32
/* Maximum data size for a regular file stored inline */
#define RAMFS_FILE_MAX  4096

void      ramfs_init(void);
vnode_t  *ramfs_root(void);

/* Create a directory entry under a ramfs directory vnode */
vnode_t  *ramfs_mkdir(vnode_t *parent_dir, const char *name);

/* Create a regular file with fixed content (read-only seeded file) */
vnode_t  *ramfs_create_file(vnode_t *parent_dir, const char *name,
                             const char *data, uint32_t size);

/* Create a device-backed file (ops provided by caller, e.g. devfs/procfs) */
vnode_t  *ramfs_create_node(vnode_t *parent_dir, const char *name,
                              uint16_t type, vnode_ops_t *ops, void *priv);
