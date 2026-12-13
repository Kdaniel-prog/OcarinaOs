#pragma once
#include <stdint.h>
#include <stddef.h>
/* Virtual filesystem: vnodes, mounts, path resolution. See docs/filesystems.md. */

#define VFS_PATH_MAX    1024
#define VFS_NAME_MAX    255
#define VFS_MOUNT_MAX   16

/* File type bits, same values as Linux S_IF* */
#define VFS_TYPE_MASK   0xF000
#define VFS_TYPE_FIFO   0x1000
#define VFS_TYPE_CHR    0x2000
#define VFS_TYPE_DIR    0x4000
#define VFS_TYPE_BLK    0x6000
#define VFS_TYPE_REG    0x8000
#define VFS_TYPE_LNK    0xA000
#define VFS_TYPE_SOCK   0xC000

/* Open flags (subset of Linux O_* used internally) */
#define VFS_O_RDONLY    0
#define VFS_O_WRONLY    1
#define VFS_O_RDWR      2

/* Negative return codes use Linux errno values */
#define VFS_ERROR_NOT_FOUND      (-2)
#define VFS_ERROR_IO             (-5)
#define VFS_ERROR_BAD_FILE       (-9)
#define VFS_ERROR_NO_MEMORY      (-12)
#define VFS_ERROR_EXISTS         (-17)
#define VFS_ERROR_CROSS_DEVICE   (-18)
#define VFS_ERROR_NOT_DIRECTORY  (-20)
#define VFS_ERROR_IS_DIRECTORY   (-21)
#define VFS_ERROR_INVALID        (-22)
#define VFS_ERROR_FILE_TOO_BIG   (-27)
#define VFS_ERROR_NO_SPACE       (-28)
#define VFS_ERROR_READ_ONLY      (-30)
#define VFS_ERROR_NAME_TOO_LONG  (-36)
#define VFS_ERROR_NOT_SUPPORTED  (-38)
#define VFS_ERROR_NOT_EMPTY      (-39)
#define VFS_ERROR_LOOP           (-40)

struct vnode;
struct mount;

/* Device numbers as Linux new_encode_dev packs them: minor bits 0-7, major bits 8-19, upper minor bits 20-31. */
#define VFS_DEVICE_MINOR_LOW_MASK   0xFFu
#define VFS_DEVICE_MAJOR_MASK       0xFFFu
#define VFS_DEVICE_MAJOR_SHIFT      8
#define VFS_DEVICE_MINOR_HIGH_SHIFT 12
static inline uint32_t vfs_device_encode(uint32_t major, uint32_t minor) {
    return (minor & VFS_DEVICE_MINOR_LOW_MASK) | (major << VFS_DEVICE_MAJOR_SHIFT) |
           ((minor & ~VFS_DEVICE_MINOR_LOW_MASK) << VFS_DEVICE_MINOR_HIGH_SHIFT);
}
static inline uint32_t vfs_device_major(uint32_t device) { return (device >> VFS_DEVICE_MAJOR_SHIFT) & VFS_DEVICE_MAJOR_MASK; }
static inline uint32_t vfs_device_minor(uint32_t device) {
    return (device & VFS_DEVICE_MINOR_LOW_MASK) | ((device >> VFS_DEVICE_MINOR_HIGH_SHIFT) & ~VFS_DEVICE_MINOR_LOW_MASK);
}

typedef struct vfs_directory_entry {
    uint64_t inode_number;
    uint16_t type;                       /* VFS_TYPE_* */
    char     name[VFS_NAME_MAX + 1];
} vfs_directory_entry_t;

/* Operations a filesystem implements; NULL entries mean "not supported". */
struct open_file;

typedef struct vnode_ops {
    int     (*open) (struct vnode *vn, int flags);
    void    (*close)(struct vnode *vn);
    int64_t (*read) (struct vnode *vn, void *buffer, uint64_t offset, uint64_t length);
    int64_t (*write)(struct vnode *vn, const void *buffer, uint64_t offset, uint64_t length);
    int     (*lookup)(struct vnode *dir, const char *name, struct vnode **out);
    /* Physical address behind file offset `offset` and the bytes mappable from there, for MAP_SHARED (0 = none). */
    uint64_t (*mmap_phys)(struct vnode *vn, uint64_t offset, uint64_t *size_out);
    /* Device nodes with state per open file (DRM): set the file's own operations and private_data, or fail. */
    int      (*file_open)(struct vnode *vn, struct open_file *file);
    /* DRM GEM: the object vnode behind an mmap offset (*offset made relative), referenced for the caller; NULL + *error. */
    struct vnode *(*mmap_redirect)(struct open_file *file, uint64_t *offset, int *error);
    /* Ready mask (POLLIN=0x001, POLLOUT=0x004) for device nodes. */
    int      (*poll)(struct vnode *vn, int events);
    /* Device-specific ioctl; returns a Linux result (negative errno on failure). */
    int64_t  (*ioctl)(struct vnode *vn, uint64_t request, uint64_t argument);
    /* Next entry at *cursor; returns 1 with *entry filled, 0 at the end, <0 on error. */
    int      (*readdir)(struct vnode *dir, uint64_t *cursor, vfs_directory_entry_t *entry);
    /* Create a node of type (mode & VFS_TYPE_MASK): regular file, directory or FIFO. */
    int      (*create)(struct vnode *dir, const char *name, uint32_t mode, struct vnode **out);
    int      (*unlink)(struct vnode *dir, const char *name, int remove_directory);
    int      (*rename)(struct vnode *old_dir, const char *old_name, struct vnode *new_dir, const char *new_name);
    int      (*symlink)(struct vnode *dir, const char *name, const char *target);
    int64_t  (*readlink)(struct vnode *vn, char *buffer, uint64_t size);
    int      (*truncate)(struct vnode *vn, uint64_t size);
    /* Physical page backing page_index of the file for shared mappings (allocates; 0 = unsupported). */
    uint64_t (*page)(struct vnode *vn, uint64_t page_index);
    /* Page shared read-only by private mappings: referenced if PMM-managed, else permanent (docs/memory.md). */
    uint64_t (*read_page)(struct vnode *vnode, uint64_t page_index);
    /* Makes everything written to vn's filesystem durable: journal commit plus device cache flush. */
    int      (*sync)(struct vnode *vn);
} vnode_ops_t;

/* Abstract file-system node */
typedef struct vnode {
    uint16_t        type;           /* VFS_TYPE_* */
    uint16_t        permissions;    /* rwx bits (07777), 0 = filesystem default */
    uint32_t        link_count;
    uint64_t        size;           /* bytes (0 for devices) */
    uint64_t        inode_number;
    uint32_t        represented_device;  /* device nodes: vfs_device_encode(major, minor), reported as st_rdev */
    uint32_t        uid, gid;
    int64_t         modification_time;  /* seconds since the epoch */
    vnode_ops_t    *ops;
    void           *private;        /* filesystem-private data */
    struct mount   *mount;          /* filesystem mount this vnode belongs to (NULL = boot ramfs) */
} vnode_t;

typedef struct mount {
    char        path[VFS_PATH_MAX]; /* mount point, e.g. "/mnt/ata0" */
    vnode_t    *covered;            /* directory hidden by the mount (NULL for "/") */
    vnode_t    *root;               /* root vnode of this filesystem */
    uint32_t    device_number;
} mount_t;

void     vfs_init(void);
int      vfs_mount(const char *path, vnode_t *root);
int      vfs_mount_count(void);
const mount_t *vfs_mount_at(int index);

/* Path resolution; paths are absolute. */
int      vfs_lookup(const char *path, vnode_t **out);              /* follows symlinks */
int      vfs_lookup_no_follow(const char *path, vnode_t **out);    /* keeps a final symlink */
/* Resolves all but the last component: *directory and the last name (VFS_NAME_MAX + 1 bytes). */
int      vfs_lookup_parent(const char *path, vnode_t **directory, char *last_name);
uint32_t vfs_device_number(const vnode_t *vn);

int      vfs_open (const char *path, int flags, vnode_t **out);
void     vfs_close(vnode_t *vn);
void     vfs_retain(vnode_t *vn);   /* extra reference released by vfs_close (open files, mappings) */
int64_t  vfs_read (vnode_t *vn, void *buffer, uint64_t offset, uint64_t length);
int64_t  vfs_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length);
int      vfs_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry);
int      vfs_create(const char *path, uint32_t mode, vnode_t **out);
int      vfs_unlink(const char *path, int remove_directory);
int      vfs_rename(const char *old_path, const char *new_path);
int      vfs_symlink(const char *target, const char *path);
int64_t  vfs_readlink(vnode_t *vn, char *buffer, uint64_t size);
int      vfs_truncate(vnode_t *vnode, uint64_t size);
int      vfs_sync(vnode_t *vn);     /* fsync, fdatasync and syncfs */
int      vfs_sync_all(void);        /* sync: every mounted filesystem */

/* Absolute canonical form of path relative to base (both NUL-terminated); returns 0 or -ENAMETOOLONG. */
int      vfs_path_join(const char *base, const char *path, char *out);
