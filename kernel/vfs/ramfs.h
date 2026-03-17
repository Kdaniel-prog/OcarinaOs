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

/* Enumerate directory (0-based index). Returns 0 and fills name/type on success,
 * -1 if idx >= entry count. type_out receives VFS_TYPE_REG, VFS_TYPE_DIR, etc. */
int ramfs_readdir(vnode_t *dir, int idx, char name_out[64], uint16_t *type_out);

/* Remove a named entry from a ramfs directory (does not free vnode storage). */
int ramfs_remove(vnode_t *dir, const char *name);

/*
 * Create a large file backed by an external kernel-virtual memory buffer.
 * The buffer is NOT copied — caller must keep it alive (e.g. Limine modules).
 * Used to expose ld.so / glibc / other shared libs loaded by Limine.
 */
vnode_t *ramfs_create_bigfile(vnode_t *parent_dir, const char *name,
                               const void *data, uint64_t size);
