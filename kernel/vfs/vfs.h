#pragma once
#include <stdint.h>
#include <stddef.h>

/* Maximum path length and open files per VFS table */
#define VFS_PATH_MAX    256
#define VFS_MOUNT_MAX   16

/* File type flags (same bits as Linux S_IF*) */
#define VFS_TYPE_REG    0x8000   /* regular file   */
#define VFS_TYPE_DIR    0x4000   /* directory      */
#define VFS_TYPE_CHR    0x2000   /* char device    */

/* Open flags (subset of Linux O_* used internally) */
#define VFS_O_RDONLY    0
#define VFS_O_WRONLY    1
#define VFS_O_RDWR      2

struct vnode;
struct mount;

/* Operations that every filesystem must implement */
typedef struct vnode_ops {
    int     (*open) (struct vnode *vn, int flags);
    void    (*close)(struct vnode *vn);
    int64_t (*read) (struct vnode *vn, void *buf, uint64_t off, uint64_t len);
    int64_t (*write)(struct vnode *vn, const void *buf, uint64_t off, uint64_t len);
    /* lookup: find child named 'name' under directory vn, fill *out */
    int     (*lookup)(struct vnode *vn, const char *name, struct vnode **out);
    /* mmap_phys: physical address behind file offset `offset` and the bytes mappable from there (MAP_SHARED).
     * Returns 0 if the device does not support memory-mapping. */
    uint64_t (*mmap_phys)(struct vnode *vn, uint64_t offset, uint64_t *size_out);
    /* poll: return bitmask of ready events (POLLIN=0x001, POLLOUT=0x004).
     * Returns 0 if no requested events are currently ready. */
    int      (*poll)(struct vnode *vn, int events);
    /* Device-specific ioctl; returns a Linux result (negative errno on failure). */
    int64_t  (*ioctl)(struct vnode *vn, uint64_t request, uint64_t argument);
} vnode_ops_t;

/* Abstract file-system node */
typedef struct vnode {
    uint16_t        type;       /* VFS_TYPE_* */
    uint32_t        size;       /* file size in bytes (0 for devices) */
    vnode_ops_t    *ops;
    void           *private;    /* filesystem-private data */
    struct mount   *mount;      /* filesystem this node belongs to */
} vnode_t;

/* Mount-point entry */
typedef struct mount {
    char        path[VFS_PATH_MAX]; /* mount point, e.g. "/dev" */
    vnode_t    *root;               /* root vnode of this filesystem */
} mount_t;

/* ── Public API ──────────────────────────────────────────────────── */

void     vfs_init(void);
int      vfs_mount(const char *path, vnode_t *root);

/* Resolve a path to a vnode (walks mount table + filesystem tree) */
int      vfs_lookup(const char *path, vnode_t **out);

/* High-level file operations (used by syscall layer) */
int      vfs_open (const char *path, int flags, vnode_t **out);
void     vfs_close(vnode_t *vn);
int64_t  vfs_read (vnode_t *vn, void *buf, uint64_t off, uint64_t len);
int64_t  vfs_write(vnode_t *vn, const void *buf, uint64_t off, uint64_t len);
