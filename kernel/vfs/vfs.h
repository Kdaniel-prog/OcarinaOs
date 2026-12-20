#pragma once
#include <stdint.h>
#include <stddef.h>
/* Virtual filesystem: vnodes, mounts, path resolution. See docs/kernel/filesystems.md. */

#define VFS_PATH_MAX    1024
#define VFS_NAME_MAX    255
#define VFS_MOUNT_MAX   32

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
#define VFS_O_RDWR      2

/* Negative return codes use Linux errno values */
#define VFS_ERROR_NOT_PERMITTED  (-1)
#define VFS_ERROR_NOT_FOUND      (-2)
#define VFS_ERROR_IO             (-5)
#define VFS_ERROR_BAD_FILE       (-9)
#define VFS_ERROR_BUSY           (-16)
#define VFS_ERROR_NO_MEMORY      (-12)
#define VFS_ERROR_ACCESS         (-13)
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
struct dentry;
struct open_file;
struct poll_table;
struct block_device;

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

/* Access masks of permission checks, same values as Linux MAY_* */
#define VFS_MAY_EXEC    1
#define VFS_MAY_WRITE   2
#define VFS_MAY_READ    4
#define VFS_PERMISSION_BITS 07777

typedef struct vfs_directory_entry {
    uint64_t inode_number;
    uint16_t type;                       /* VFS_TYPE_* */
    char     name[VFS_NAME_MAX + 1];
} vfs_directory_entry_t;

/* Mode bits and owner of a node: chmod, chown and the owner of a new node. */
typedef struct vfs_attributes {
    uint32_t permissions;   /* VFS_PERMISSION_BITS */
    uint32_t uid, gid;
} vfs_attributes_t;

/* Volume numbers of statfs: sizes are counts of block_size bytes. */
typedef struct vfs_statistics {
    uint32_t magic;             /* Linux f_type */
    uint32_t block_size;
    uint64_t blocks, free_blocks, available_blocks;
    uint64_t files, free_files;
    uint32_t name_length_max;
    uint32_t read_only;
} vfs_statistics_t;

/* Operations a filesystem or device implements; NULL entries mean "not supported". See docs/kernel/filesystems.md. */
typedef struct vnode_ops {
    /* Called once per new open file description, and when the last descriptor and mapping of it are gone. */
    int     (*open) (struct vnode *vnode, struct open_file *file);
    void    (*close)(struct vnode *vnode, struct open_file *file);
    /* Last reference dropped (once per drop to zero): evict the in-memory node, free it on disk when unlinked. */
    void    (*release)(struct vnode *vnode);
    /* buffer is always kernel memory; the syscall layer copies user memory outside every filesystem lock. */
    int64_t (*read) (struct vnode *vn, void *buffer, uint64_t offset, uint64_t length);
    int64_t (*write)(struct vnode *vn, const void *buffer, uint64_t offset, uint64_t length);
    /* *out gets a new reference. */
    int     (*lookup)(struct vnode *dir, const char *name, struct vnode **out);
    /* Physical address behind file offset `offset` and the bytes mappable from there, for MAP_SHARED (0 = none). */
    uint64_t (*mmap_phys)(struct vnode *vn, uint64_t offset, uint64_t *size_out);
    /* GEM objects, Linux files: the vnode behind an mmap of length bytes at *offset (made relative), referenced for the caller; NULL + *error. */
    struct vnode *(*mmap_redirect)(struct open_file *file, uint64_t *offset, uint64_t length, int *error);
    /* Ready mask (POLLIN=0x001, POLLOUT=0x004) for device nodes. */
    int      (*poll)(struct vnode *vn, int events, struct poll_table *table);   /* registers its wait queues (poll_wait) */
    /* Device-specific ioctl; returns a Linux result (negative errno on failure). */
    int64_t  (*ioctl)(struct vnode *vn, uint64_t request, uint64_t argument);
    /* Next entry at *cursor; returns 1 with *entry filled, 0 at the end, <0 on error. */
    int      (*readdir)(struct vnode *dir, uint64_t *cursor, vfs_directory_entry_t *entry);
    /* Create a node of type (mode & VFS_TYPE_MASK): regular file, directory or FIFO; *out gets a new reference. */
    int      (*create)(struct vnode *dir, const char *name, uint32_t mode, struct vnode **out);
    int      (*unlink)(struct vnode *dir, const char *name, int remove_directory);
    int      (*rename)(struct vnode *old_dir, const char *old_name, struct vnode *new_dir, const char *new_name);
    int      (*symlink)(struct vnode *dir, const char *name, const char *target);
    int64_t  (*readlink)(struct vnode *vn, char *buffer, uint64_t size);
    /* Magic link (a namespace file in /proc/<pid>/ns): the dentry it opens, with a reference, instead of a path to resolve. */
    int      (*follow)(struct vnode *link, struct dentry **target);
    int      (*truncate)(struct vnode *vn, uint64_t size);
    /* Page backing page_index for MAP_SHARED, with a reference for the caller (0 = out of memory); may carry PTE memory-type bits (PWT, PCD, PAT). */
    uint64_t (*page)(struct vnode *vn, uint64_t page_index);
    /* Page shared read-only by private mappings: referenced if PMM-managed, else permanent (docs/kernel/memory.md). */
    uint64_t (*read_page)(struct vnode *vnode, uint64_t page_index);
    /* Makes everything written to vn's filesystem durable: journal commit plus device cache flush. */
    int      (*sync)(struct vnode *vn);
    /* Stores new mode bits and owner in the vnode and on disk; NULL keeps them in memory (boot ramfs) or refuses them. */
    int      (*set_attributes)(struct vnode *vnode, const vfs_attributes_t *attributes);
    /* Sizes and free space of the volume vnode lives on; set on every table of a volume filesystem. */
    int      (*statistics)(struct vnode *vnode, vfs_statistics_t *out);
    /* umount on the mount root: VFS_ERROR_BUSY while another node is in use, else writes back and frees the volume and root. */
    int      (*unmount)(struct vnode *root);
    /* The operations run under the VFS lock alone; without it they run under the kernel lock (docs/kernel/filesystems.md, "Locking"). */
    int      lock_free;
    /* Every operation takes the filesystem's own locks, so vfs_operation_begin takes none (Linux: no BKL, no VFS mutex). */
    int      locks_itself;
} vnode_ops_t;

#define VNODE_FLAG_CASE_INSENSITIVE  0x1    /* directory matches names without case: no negative dentries */
#define VNODE_FLAG_RELEASE_PENDING   0x2    /* release operation running; see vnode_release_finish */
#define VNODE_FLAG_MODE_SET          0x4    /* permissions hold the real mode bits, even 0 */
#define VNODE_FLAG_UNCACHED_NAMES    0x8    /* dynamic entries such as /proc/<pid> bypass both positive and negative caching */
#define VNODE_FLAG_SEALABLE          0x10   /* a memfd: fcntl F_ADD_SEALS and F_GET_SEALS work on it */

/* File seals, the values of Linux F_SEAL_* (memfd_create(2)); vfs_write, vfs_truncate and mmap enforce them. */
#define VNODE_SEAL_SEAL          0x01   /* no more seals */
#define VNODE_SEAL_SHRINK        0x02
#define VNODE_SEAL_GROW          0x04
#define VNODE_SEAL_WRITE         0x08   /* added only while no shared mapping may write */
#define VNODE_SEAL_FUTURE_WRITE  0x10   /* existing writable mappings keep writing, nothing new may */
#define VNODE_SEAL_EXEC          0x20   /* the execute bits never change */
#define VNODE_SEALS_ALL          0x3F

/* In-memory inode: one per filesystem object, freed by its filesystem after the last vnode_release. */
typedef struct vnode {
    uint32_t        reference_count;    /* dentries, open files, mappings and kernel users */
    uint16_t        flags;          /* VNODE_FLAG_* */
    uint16_t        type;           /* VFS_TYPE_* */
    uint16_t        permissions;    /* rwx bits (07777), 0 without VNODE_FLAG_MODE_SET = filesystem default */
    uint8_t         seals;          /* VNODE_SEAL_* */
    uint32_t        link_count;
    uint64_t        size;           /* bytes (0 for devices) */
    uint64_t        inode_number;
    uint32_t        represented_device;  /* device nodes: vfs_device_encode(major, minor), reported as st_rdev */
    uint32_t        uid, gid;
    int64_t         modification_time;  /* seconds since the epoch */
    vnode_ops_t    *ops;
    void           *private;        /* filesystem-private data */
    struct mount   *mount;          /* filesystem mount this vnode belongs to (NULL = boot ramfs) */
    struct dentry  *aliases;        /* dentries naming this vnode */
    void           *page_tree;      /* page_cache.c: radix tree of this vnode's cached pages */
    struct cached_page *dirty_pages;    /* page_cache.c: this vnode's pages a mapping wrote */
    uint8_t         page_tree_height;   /* 0: page_tree is the page at index 0 itself */
    int32_t         writable_mappings;  /* atomic: shared mappings that may write, -1 after F_SEAL_WRITE (Linux i_mmap_writable) */
} vnode_t;

typedef struct mount {
    char            path[VFS_PATH_MAX]; /* mount point, e.g. "/mnt/ata0" */
    struct dentry  *covered;            /* directory hidden by the mount (NULL for "/"), referenced */
    struct dentry  *root;               /* root dentry of this filesystem, referenced */
    uint32_t        device_number;
    const char     *filesystem_type;   /* name in /proc/self/mountinfo, e.g. "ext4" */
    uint32_t        filesystem_magic;  /* f_type of statfs */
    struct block_device *device;       /* volume source, referenced by disk_mount.c; NULL for ramfs */
    int             detached;          /* umount in progress: path walks no longer enter it */
} mount_t;

/* Permission policy of the calling personality (docs/kernel/kernel-hardening.md, "File permissions"); without one every check passes. */
typedef struct vfs_access_control {
    int  (*permission)(const vnode_t *vnode, int mask);                      /* 0 or -EACCES */
    int  (*may_delete)(const vnode_t *directory, const vnode_t *victim);     /* write + search, sticky bit */
    void (*new_owner)(const vnode_t *directory, uint32_t type, vfs_attributes_t *attributes); /* uid, gid, mode */
} vfs_access_control_t;

void     vfs_set_access_control(const vfs_access_control_t *access_control);
int      vfs_permission(const vnode_t *vnode, int mask);
/* File type and mode bits as stat reports them, with the defaults for nodes that leave permissions at 0. */
uint32_t vfs_vnode_mode(const vnode_t *vnode);
/* chmod and chown after the caller's checks: EPERM where the filesystem keeps a fixed owner and mode (FAT, exFAT, NTFS). */
int      vfs_set_attributes(vnode_t *vnode, const vfs_attributes_t *attributes);

void     vfs_init(void);
/* Mounts the filesystem whose root vnode is root (the mount takes over the caller's reference). */
int      vfs_mount(const char *path, vnode_t *root);
/* Names the filesystem of the mount whose root is root (default: ramfs); type is a static string. */
void     vfs_mount_describe(vnode_t *root, const char *type, uint32_t magic);
/* umount(2): the mount at path leaves the namespace; *device gets the volume's device (NULL for none). */
int      vfs_unmount(const char *path, struct block_device **device);
/* Mount slots in use or free below the highest one; vfs_mount_at returns NULL for a free slot. */
int      vfs_mount_count(void);
const mount_t *vfs_mount_at(int index);
int      vfs_mount_index(const mount_t *mount);

/* Brackets a call into vnode's operations with the lock they need; vfs_operation_end gets the begin's result. */
int      vfs_operation_begin(const vnode_t *vnode);
void     vfs_operation_end(int lock_taken);

void     vnode_retain(vnode_t *vnode);
void     vnode_release(vnode_t *vnode);
/* For release operations after taking their lock: clears the pending flag; 1 if nobody took a new reference meanwhile. */
int      vnode_release_finish(vnode_t *vnode);
/* Linux mapping_map_writable: 0 once F_SEAL_WRITE denied writable shared mappings. */
int      vnode_writable_mapping_claim(vnode_t *vnode);
void     vnode_writable_mapping_release(vnode_t *vnode);
/* Linux mapping_deny_writable: 0 while a writable shared mapping exists. */
int      vnode_writable_mappings_deny(vnode_t *vnode);
/* Referenced, or a release operation is waiting for the volume lock: the filesystem must not free it yet. */
static inline int vnode_in_use(const vnode_t *vnode) {
    return vnode->reference_count || (vnode->flags & VNODE_FLAG_RELEASE_PENDING);
}

/* Path resolution; paths are absolute and results carry a new reference (vnode_release / dentry_release). */
int      vfs_lookup(const char *path, vnode_t **out);              /* follows symlinks */
int      vfs_lookup_no_follow(const char *path, vnode_t **out);    /* keeps a final symlink */
int      vfs_lookup_dentry(const char *path, int follow_final, struct dentry **out);
uint32_t vfs_device_number(const vnode_t *vn);

int64_t  vfs_read (vnode_t *vn, void *buffer, uint64_t offset, uint64_t length);
int64_t  vfs_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length);
int      vfs_readdir(vnode_t *dir, uint64_t *cursor, vfs_directory_entry_t *entry);
/* Creates path; *out (may be NULL) gets the new dentry with a reference. */
int      vfs_create(const char *path, uint32_t mode, struct dentry **out);
int      vfs_unlink(const char *path, int remove_directory);
int      vfs_rename(const char *old_path, const char *new_path);
int      vfs_symlink(const char *target, const char *path);
int64_t  vfs_readlink(vnode_t *vn, char *buffer, uint64_t size);
int      vfs_truncate(vnode_t *vnode, uint64_t size);
int      vfs_sync(vnode_t *vn);     /* fsync, fdatasync and syncfs */
int      vfs_sync_all(void);        /* sync, shutdown and reboot: every mounted filesystem */
/* statfs: the volume of vnode; nodes of the boot ramfs without their own operation report the ramfs. */
int      vfs_statistics(vnode_t *vnode, vfs_statistics_t *out);

/* base + "/" + path (path alone when absolute), left for the walk to resolve "." and ".." after symlinks (Linux namei). */
int      vfs_path_append(const char *base, const char *path, char *out);
/* Absolute canonical form of path relative to base (both NUL-terminated); returns 0 or -ENAMETOOLONG. */
int      vfs_path_join(const char *base, const char *path, char *out);
