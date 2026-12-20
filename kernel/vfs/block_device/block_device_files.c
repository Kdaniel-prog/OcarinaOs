/* kernel/vfs/block_device/block_device_files.c — /dev/sdX, /dev/sdXN, /dev/nvme0n1pN nodes with the Linux block ioctls. */
#include "block_device_files.h"
#include "block_passthrough.h"
#include "vfs/notify.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include "sched/kernel_lock.h"
#include <stddef.h>

#define BLOCK_IOCTL_REREAD_PARTITIONS   0x125F   /* BLKRRPART */
#define BLOCK_IOCTL_SIZE_IN_512_SECTORS 0x1260   /* BLKGETSIZE */
#define BLOCK_IOCTL_FLUSH_BUFFERS       0x1261   /* BLKFLSBUF */
#define BLOCK_IOCTL_LOGICAL_SECTOR_SIZE 0x1268   /* BLKSSZGET */
#define BLOCK_IOCTL_PHYSICAL_SECTOR_SIZE 0x127B  /* BLKPBSZGET */
#define BLOCK_IOCTL_SIZE_IN_BYTES       0x80081272 /* BLKGETSIZE64 */
#define BLOCK_IOCTL_DISCARD             0x1277   /* BLKDISCARD: {start, length} in bytes */
#define LINUX_SECTOR_SIZE               512
#define BLOCK_FILE_SPAN_SECTORS_MAXIMUM 0x10000   /* sectors per block_read or block_write of one file transfer */
#define ERRNO_BUSY                      16
#define DEVICE_DIRECTORY                "/dev/"
#define BLOCK_FILE_PERMISSIONS          0660

static vnode_ops_t block_device_file_ops;
static vnode_t *device_directory;
static spinlock_t block_file_lock = SPINLOCK_INITIALIZER;   /* every node's device pointer, which removal clears; a leaf lock */

/* One read or write of a block device file at a byte offset. */
typedef struct {
    void    *buffer;
    uint64_t offset;
    uint64_t length;
    int      writing;
} block_file_request_t;

/* A partial sector: read it, then copy into it and write it back, or copy out of it. */
static int block_device_file_partial(block_device_t *device, const block_file_request_t *request, uint8_t *sector) {
    uint64_t sector_number = request->offset / device->sector_size;
    if (block_read(device, sector_number, 1, sector) < 0) return 0;
    uint8_t *within = sector + request->offset % device->sector_size;
    if (!request->writing) {
        memory_copy(request->buffer, within, request->length);
        return 1;
    }
    memory_copy(within, request->buffer, request->length);
    return block_write(device, sector_number, 1, sector) == 0;
}

/* Aligned spans go to the block layer whole, so the disk sees several requests in flight; partial sectors go through one sector buffer. */
static int64_t block_device_file_copy(block_device_t *device, const block_file_request_t *request) {
    uint64_t sector_size = device->sector_size, device_bytes = device->sector_count * sector_size;
    uint64_t length = request->length, done = 0;
    if (request->offset >= device_bytes) return request->writing ? VFS_ERROR_NO_SPACE : 0;
    if (length > device_bytes - request->offset) length = device_bytes - request->offset;
    uint8_t *sector = NULL;
    int64_t result = 0;
    while (done < length) {
        block_file_request_t part = { (uint8_t *)request->buffer + done, request->offset + done, 0, request->writing };
        uint64_t in_sector = part.offset % sector_size, sectors = in_sector ? 0 : (length - done) / sector_size;
        if (sectors > BLOCK_FILE_SPAN_SECTORS_MAXIMUM) sectors = BLOCK_FILE_SPAN_SECTORS_MAXIMUM;
        if (sectors) {
            int status = part.writing ? block_write(device, part.offset / sector_size, (uint32_t)sectors, part.buffer)
                                      : block_read(device, part.offset / sector_size, (uint32_t)sectors, part.buffer);
            if (status < 0) { result = VFS_ERROR_IO; break; }
            done += sectors * sector_size;
            continue;
        }
        part.length = sector_size - in_sector < length - done ? sector_size - in_sector : length - done;
        if (!sector && !(sector = kmalloc(sector_size))) { result = VFS_ERROR_NO_MEMORY; break; }
        if (!block_device_file_partial(device, &part, sector)) { result = VFS_ERROR_IO; break; }
        done += part.length;
    }
    kfree(sector);
    return done ? (int64_t)done : result;
}

/* The node's device with a reference, or NULL once it was removed: a descriptor opened before an unplug never reaches a disk in the same slot. */
static block_device_t *block_file_device_get(const vnode_t *node) {
    uint64_t flags = spinlock_acquire_save(&block_file_lock);
    block_device_t *device = node->ops == &block_device_file_ops ? node->private : NULL;
    if (device) block_device_retain(device);
    spinlock_release_restore(&block_file_lock, flags);
    return device;
}

static int64_t block_device_file_transfer(vnode_t *vn, const block_file_request_t *request) {
    block_device_t *device = block_file_device_get(vn);
    if (!device) return VFS_ERROR_IO;
    int64_t result = block_device_file_copy(device, request);
    block_device_release(device);
    return result;
}

static int64_t block_device_file_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    return block_device_file_transfer(vn, &(block_file_request_t){ buffer, offset, length, 0 });
}

static int64_t block_device_file_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    return block_device_file_transfer(vn, &(block_file_request_t){ (void *)buffer, offset, length, 1 });
}

static int block_device_file_sync(vnode_t *vn) {
    block_device_t *device = block_file_device_get(vn);
    int result = !device || block_flush(device) < 0 ? VFS_ERROR_IO : 0;
    if (device) block_device_release(device);
    return result;
}

/* Partition nodes go away on BLKRRPART; the node is freed once nothing references it. */
static void block_device_file_release(vnode_t *vn) {
    if (vnode_release_finish(vn) && vn->link_count == 0) kfree(vn);
}

/* Partition lists, mount flags and /dev nodes still change under the kernel lock (backlog BLK-1). */
static int64_t reread_partitions(block_device_t *disk) {
    kernel_lock_acquire();
    int busy = disk->parent || disk->mounted || block_partitions_rescan(disk) < 0;
    kernel_lock_release();
    return busy ? -ERRNO_BUSY : 0;
}

/* BLKDISCARD: the byte range must be sector aligned and inside the device, as in Linux blk_ioctl_discard. */
static int64_t discard_range(block_device_t *device, uint64_t argument) {
    uint64_t range[2];
    if (copy_from_user(range, argument, sizeof(range)) < 0) return -EFAULT;
    uint64_t size = device->sector_count * device->sector_size;
    if (range[0] % device->sector_size || range[1] % device->sector_size || !range[1]) return -EINVAL;
    if (range[0] > size || range[1] > size - range[0]) return -EINVAL;
    int result = block_discard(device, range[0] / device->sector_size, range[1] / device->sector_size);
    if (result == BLOCK_DISCARD_UNSUPPORTED) return -EOPNOTSUPP;
    return result < 0 ? VFS_ERROR_IO : 0;
}

static int64_t block_device_request(block_device_t *device, uint64_t request, uint64_t argument) {
    switch (request) {
    case BLOCK_IOCTL_SIZE_IN_BYTES:
        return put_user((uint64_t)(device->sector_count * device->sector_size), argument);
    case BLOCK_IOCTL_SIZE_IN_512_SECTORS:
        return put_user((uint64_t)(device->sector_count * device->sector_size / LINUX_SECTOR_SIZE), argument);
    case BLOCK_IOCTL_LOGICAL_SECTOR_SIZE:
    case BLOCK_IOCTL_PHYSICAL_SECTOR_SIZE:
        return put_user((uint32_t)device->sector_size, argument);
    case BLOCK_IOCTL_FLUSH_BUFFERS:
        return block_flush(device) < 0 ? VFS_ERROR_IO : 0;
    case BLOCK_IOCTL_DISCARD:
        return discard_range(device, argument);
    case BLOCK_IOCTL_REREAD_PARTITIONS:
        return reread_partitions(device);
    default:
        return block_passthrough_ioctl(device, request, argument);
    }
}

/* The user copies may sleep, so the ioctl holds the device across them. */
static int64_t block_device_file_ioctl(vnode_t *vn, uint64_t request, uint64_t argument) {
    block_device_t *device = block_file_device_get(vn);
    if (!device) return VFS_ERROR_IO;
    int64_t result = block_device_request(device, request, argument);
    block_device_release(device);
    return result;
}

/* read and write without the kernel lock (KLOCK-1); the position races like Linux's for block devices. */
static int64_t block_file_read(open_file_t *file, void *buffer, uint64_t count) {
    uint64_t position = __atomic_load_n(&file->position, __ATOMIC_RELAXED);
    int64_t result = vfs_read(file->vnode, buffer, position, count);
    if (result > 0) {
        __atomic_store_n(&file->position, position + (uint64_t)result, __ATOMIC_RELAXED);
        file_notify(file, VFS_NOTIFY_ACCESS);
    }
    return result;
}

static int64_t block_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    uint64_t position = (file->status_flags & O_APPEND) ? file->vnode->size : __atomic_load_n(&file->position, __ATOMIC_RELAXED);
    int64_t result = vfs_write(file->vnode, buffer, position, count);
    if (result > 0) {
        __atomic_store_n(&file->position, position + (uint64_t)result, __ATOMIC_RELAXED);
        file_notify(file, VFS_NOTIFY_MODIFY);
    }
    return result;
}

static int block_file_poll(open_file_t *file, poll_table_t *table) {
    (void)file;
    (void)table;
    return POLLIN | POLLOUT;
}

static int64_t block_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return block_device_file_ioctl(file->vnode, request, argument);
}

static const file_operations_t block_file_operations = {
    .read = block_file_read, .write = block_file_write, .poll = block_file_poll, .ioctl = block_file_ioctl,
    .release = vnode_file_release, .lock_free = 1,
};

static int block_device_file_open(vnode_t *vn, open_file_t *file) {
    (void)vn;
    file->operations = &block_file_operations;
    return 0;
}

static vnode_ops_t block_device_file_ops = {
    .open = block_device_file_open, .release = block_device_file_release, .read = block_device_file_read, .write = block_device_file_write,
    .ioctl = block_device_file_ioctl, .sync = block_device_file_sync,
};

block_device_t *block_device_file_device(const vnode_t *vnode) { return block_file_device_get(vnode); }

void block_device_file_add(block_device_t *device) {
    if (!device_directory || device->file_node || ramfs_child(device_directory, device->name)) return;
    vnode_t *node = ramfs_create_node(device_directory, device->name, VFS_TYPE_BLK, &block_device_file_ops, device);
    if (!node) return;
    node->permissions = BLOCK_FILE_PERMISSIONS;
    node->represented_device = device->device.device_number;
    node->size = device->sector_count * device->sector_size;
    vnode_retain(node);
    device->file_node = node;
}

void block_device_file_remove(block_device_t *device) {
    vnode_t *node = device->file_node;
    if (!node) return;
    uint64_t flags = spinlock_acquire_save(&block_file_lock);
    node->private = NULL;   /* open descriptors must never follow a recycled block device slot */
    spinlock_release_restore(&block_file_lock, flags);
    device->file_node = NULL;
    if (ramfs_child(device_directory, device->name) == node) ramfs_remove(device_directory, device->name);
    vnode_release(node);
}

void block_device_files_create(void) {
    if (!device_directory && vfs_lookup(DEVICE_DIRECTORY, &device_directory) < 0) return;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && device->name[0]) block_device_file_add(device);
    }
}
