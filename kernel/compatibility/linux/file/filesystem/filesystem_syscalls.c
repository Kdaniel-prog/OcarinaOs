#include "compatibility/linux/process/task.h"
#include "filesystem_information.h"

#include "compatibility/linux/process/credentials/credentials.h"
#include "vfs/block_device/block_device_files.h"
#include "vfs/mount/disk_mount.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define STATFS_DEFAULT_BLOCK_SIZE 4096
#define ZERO_CHUNK_BYTES          (64 * 1024)
#define FADVISE_ADVICE_MAXIMUM    5
#define SYNC_FILE_RANGE_FLAGS     7   /* WAIT_BEFORE | WRITE | WAIT_AFTER */

static int64_t statfs_reply(vnode_t *vnode, uint64_t buffer_address) {
    vfs_statistics_t statistics = { .block_size = STATFS_DEFAULT_BLOCK_SIZE, .name_length_max = VFS_NAME_MAX };
    int result = vfs_statistics(vnode, &statistics);
    if (result < 0 && result != VFS_ERROR_NOT_SUPPORTED) return result;
    struct statfs reply = {
        .f_type = statistics.magic ? statistics.magic : (vnode->mount ? vnode->mount->filesystem_magic : 0), .f_bsize = statistics.block_size, .f_blocks = statistics.blocks,
        .f_bfree = statistics.free_blocks, .f_bavail = statistics.available_blocks,
        .f_files = statistics.files, .f_ffree = statistics.free_files,
        .f_fsid = { (int32_t)vfs_device_number(vnode), 0 },
        .f_namelen = statistics.name_length_max, .f_frsize = statistics.block_size,
        .f_flags = (statistics.read_only ? ST_RDONLY : 0) | linux_mount_flags(vnode->mount),
    };
    return copy_to_user(buffer_address, &reply, sizeof(reply));
}

static int64_t sys_statfs(uint64_t path_address, uint64_t buffer_address) {
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path(AT_FDCWD, path_address, path);
    if (result < 0) return result;
    vnode_t *vnode;
    result = vfs_lookup(path, &vnode);
    if (result < 0) return result;
    int64_t reply = statfs_reply(vnode, buffer_address);
    vnode_release(vnode);
    return reply;
}

/* Descriptors without a volume (pipes, sockets, eventfd) report the anonymous inode filesystem, as Linux does. */
static int64_t sys_fstatfs(int64_t fd, uint64_t buffer_address) {
    open_file_t *file = fd_get_reference(linux_current_process()->files, (int)fd);
    if (!file) return -EBADF;
    int64_t reply;
    if (file->vnode) {
        reply = statfs_reply(file->vnode, buffer_address);
    } else {
        struct statfs anonymous = { .f_type = ANONYMOUS_INODE_FILESYSTEM_MAGIC, .f_bsize = STATFS_DEFAULT_BLOCK_SIZE,
                                    .f_namelen = VFS_NAME_MAX, .f_frsize = STATFS_DEFAULT_BLOCK_SIZE };
        reply = copy_to_user(buffer_address, &anonymous, sizeof(anonymous));
    }
    open_file_release(file);
    return reply;
}

/* A writable regular file for the calls that change or advise one (Linux fdget plus the S_ISREG test). */
static open_file_t *regular_file_reference(int64_t fd, int writable, int64_t *error) {
    open_file_t *file = fd_get_reference(linux_current_process()->files, (int)fd);
    *error = 0;
    if (!file) { *error = -EBADF; return NULL; }
    int denied = (file->status_flags & O_PATH) || (writable && (file->status_flags & O_ACCMODE) == O_RDONLY);
    if (denied) *error = -EBADF;
    else if (!file->vnode || file->type == VFS_TYPE_FIFO) *error = -ESPIPE;
    else if (file->type != VFS_TYPE_REG) *error = -ENODEV;
    if (*error) { open_file_release(file); return NULL; }
    return file;
}

/* Zeroes [start, end) of a file in bounded chunks: the hole of FALLOC_FL_PUNCH_HOLE and ZERO_RANGE. */
static int64_t range_zero(vnode_t *vnode, uint64_t start, uint64_t end) {
    uint64_t chunk = end - start < ZERO_CHUNK_BYTES ? end - start : ZERO_CHUNK_BYTES;
    uint8_t *zeros = kmalloc(chunk);
    if (!zeros) return -ENOMEM;
    memory_set(zeros, 0, chunk);
    int64_t result = 0;
    for (uint64_t position = start; position < end && result >= 0; position += (uint64_t)result) {
        uint64_t length = end - position < chunk ? end - position : chunk;
        result = vfs_write(vnode, zeros, position, length);
    }
    kfree(zeros);
    return result < 0 ? result : 0;
}

/* Space is not reserved: growing the size is what callers rely on, and a hole reads back as zeros (docs/kernel/filesystems.md). */
static int64_t sys_fallocate(int64_t fd, uint64_t mode, int64_t offset, int64_t length) {
    int64_t error;
    open_file_t *file = regular_file_reference(fd, 1, &error);
    if (!file) return error;
    uint64_t punch_modes = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
    int64_t result = 0;
    if (offset < 0 || length <= 0) result = -EINVAL;
    else if (mode & ~(uint64_t)(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) result = -EOPNOTSUPP;
    else if ((mode & FALLOC_FL_PUNCH_HOLE) && (mode & punch_modes) != punch_modes) result = -EOPNOTSUPP;
    else if ((mode & FALLOC_FL_PUNCH_HOLE) && (mode & FALLOC_FL_ZERO_RANGE)) result = -EINVAL;
    else if (file->status_flags & O_APPEND) result = -EPERM;
    else if ((uint64_t)length > INT64_MAX - (uint64_t)offset) result = -EFBIG;
    if (result < 0) { open_file_release(file); return result; }
    vnode_t *vnode = file->vnode;
    uint64_t end = (uint64_t)offset + (uint64_t)length;
    if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) {
        uint64_t zero_end = end < vnode->size ? end : vnode->size;
        if ((uint64_t)offset < zero_end) result = range_zero(vnode, (uint64_t)offset, zero_end);
    }
    if (result == 0 && !(mode & (FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE)) && end > vnode->size) {
        result = vfs_truncate(vnode, end);
        if (result == VFS_ERROR_NOT_SUPPORTED) result = -EOPNOTSUPP;
    }
    open_file_release(file);
    return result;
}

/* Advice about caching has no effect here: the page cache is not tuned per file (docs/kernel/memory.md). */
static int64_t sys_fadvise64(int64_t fd, int64_t offset, int64_t length, uint64_t advice) {
    open_file_t *file = fd_get_reference(linux_current_process()->files, (int)fd);
    if (!file) return -EBADF;
    int result = 0;
    if (file->type == VFS_TYPE_FIFO || !file->vnode) result = -ESPIPE;
    else if (advice > FADVISE_ADVICE_MAXIMUM || offset < 0 || length < 0) result = -EINVAL;
    open_file_release(file);
    return result;
}

static int64_t sys_readahead(int64_t fd, int64_t offset, uint64_t count) {
    (void)count;
    open_file_t *file = fd_get_reference(linux_current_process()->files, (int)fd);
    if (!file) return -EBADF;
    int result = 0;
    if ((file->status_flags & O_ACCMODE) == O_WRONLY || (file->status_flags & O_PATH)) result = -EBADF;
    else if (file->type != VFS_TYPE_REG && file->type != VFS_TYPE_BLK) result = -EINVAL;
    else if (offset < 0) result = -EINVAL;
    open_file_release(file);
    return result;
}

static int64_t sys_sync_file_range(int64_t fd, int64_t offset, int64_t length, uint64_t flags) {
    int64_t error;
    open_file_t *file = regular_file_reference(fd, 0, &error);
    if (!file) return error == -ENODEV ? -ESPIPE : error;
    int64_t result = 0;
    if ((flags & ~(uint64_t)SYNC_FILE_RANGE_FLAGS) || offset < 0 || length < 0) result = -EINVAL;
    else if (flags) result = vfs_sync(file->vnode);
    open_file_release(file);
    return result;
}

#define ENOTBLK 15

/* mount(2) for a block device node: the filesystem type is probed, flags and data are not supported yet (docs/desktop/installer.md). */
static int64_t sys_mount(uint64_t source_address, uint64_t target_address, uint64_t type_address, uint64_t flags) {
    (void)type_address;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (flags) return -EINVAL;
    char source_path[VFS_PATH_MAX], target_path[VFS_PATH_MAX];
    int result = linux_resolve_path(AT_FDCWD, source_address, source_path);
    if (result == 0) result = linux_resolve_path(AT_FDCWD, target_address, target_path);
    if (result < 0) return result;
    vnode_t *source;
    if ((result = vfs_lookup(source_path, &source)) < 0) return result;
    block_device_t *device = block_device_file_device(source);
    vnode_release(source);
    if (!device) return -ENOTBLK;
    result = device->mounted ? -EBUSY : disk_mount_at(device, target_path, NULL);
    block_device_release(device);
    return result;
}

/* umount2(2) without flags: EBUSY while a file, working directory or mapping still uses the volume. */
static int64_t sys_umount2(uint64_t target_address, uint64_t flags) {
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (flags) return -EINVAL;
    char target_path[VFS_PATH_MAX];
    int result = linux_resolve_path(AT_FDCWD, target_address, target_path);
    return result < 0 ? result : disk_unmount(target_path);
}

void linux_register_filesystem_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 165, sys_mount);
    SYSCALL(table, 166, sys_umount2);
    SYSCALL(table, 137, sys_statfs);
    SYSCALL(table, 138, sys_fstatfs);
    SYSCALL(table, 187, sys_readahead);
    SYSCALL(table, 221, sys_fadvise64);
    SYSCALL(table, 277, sys_sync_file_range);
    SYSCALL(table, 285, sys_fallocate);
}
