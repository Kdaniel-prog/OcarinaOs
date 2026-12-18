/* kernel/vfs/block_device_files.c — /dev/sdX, /dev/sdXN, /dev/nvme0n1pN nodes with the Linux block ioctls. */
#include "block_device_files.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "compatibility/linux/process/task.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define BLOCK_IOCTL_REREAD_PARTITIONS   0x125F   /* BLKRRPART */
#define BLOCK_IOCTL_SIZE_IN_512_SECTORS 0x1260   /* BLKGETSIZE */
#define BLOCK_IOCTL_FLUSH_BUFFERS       0x1261   /* BLKFLSBUF */
#define BLOCK_IOCTL_LOGICAL_SECTOR_SIZE 0x1268   /* BLKSSZGET */
#define BLOCK_IOCTL_PHYSICAL_SECTOR_SIZE 0x127B  /* BLKPBSZGET */
#define BLOCK_IOCTL_SIZE_IN_BYTES       0x80081272 /* BLKGETSIZE64 */
#define BLOCK_IOCTL_DISCARD             0x1277   /* BLKDISCARD: {start, length} in bytes */
#define LINUX_SECTOR_SIZE               512
#define ERRNO_BUSY                      16
#define ERRNO_NOT_TERMINAL              25
#define DEVICE_DIRECTORY                "/dev/"
#define BLOCK_FILE_PERMISSIONS          0660

static vnode_ops_t block_device_file_ops;
static vnode_t *device_directory;

/* One read or write of a block device file at a byte offset. */
typedef struct {
    void    *buffer;
    uint64_t offset;
    uint64_t length;
    int      writing;
} block_file_request_t;

/* Moves the bytes, reading whole sectors and writing back the partial ones; the caller holds the device. */
static int64_t block_device_file_copy(block_device_t *device, const block_file_request_t *request) {
    uint8_t *buffer = request->buffer;
    uint64_t offset = request->offset, length = request->length;
    int writing = request->writing;
    uint64_t sector_size = device->sector_size;
    uint64_t device_bytes = device->sector_count * sector_size;
    if (offset >= device_bytes) return writing ? VFS_ERROR_NO_SPACE : 0;
    if (length > device_bytes - offset) length = device_bytes - offset;
    uint8_t *sector = kmalloc(sector_size);
    if (!sector) return VFS_ERROR_NO_MEMORY;
    uint64_t done = 0;
    int64_t result = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint64_t sector_number = position / sector_size;
        uint64_t in_sector = position % sector_size;
        uint64_t chunk = sector_size - in_sector;
        if (chunk > length - done) chunk = length - done;
        if ((!writing || chunk != sector_size) && block_read(device, sector_number, 1, sector) < 0) { result = VFS_ERROR_IO; break; }
        if (writing) {
            memory_copy(sector + in_sector, buffer + done, chunk);
            if (block_write(device, sector_number, 1, sector) < 0) { result = VFS_ERROR_IO; break; }
        } else {
            memory_copy(buffer + done, sector + in_sector, chunk);
        }
        done += chunk;
    }
    kfree(sector);
    return done ? (int64_t)done : result;
}

/* An unplugged device fails every request, so a descriptor opened before the unplug never reaches a disk in the same slot. */
static int64_t block_device_file_transfer(vnode_t *vn, const block_file_request_t *request) {
    block_device_t *device = vn->private;
    if (!device) return VFS_ERROR_IO;
    block_device_retain(device);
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
    return !vn->private || block_flush(vn->private) < 0 ? VFS_ERROR_IO : 0;
}

/* Partition nodes go away on BLKRRPART; the node is freed once nothing references it. */
static void block_device_file_release(vnode_t *vn) {
    if (vnode_release_finish(vn) && vn->link_count == 0) kfree(vn);
}

static int64_t reread_partitions(block_device_t *disk) {
    if (disk->parent || disk->mounted || block_partitions_rescan(disk) < 0) return -ERRNO_BUSY;
    return 0;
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
        return -ERRNO_NOT_TERMINAL;
    }
}

/* The user copies may sleep, so the ioctl holds the device across them. */
static int64_t block_device_file_ioctl(vnode_t *vn, uint64_t request, uint64_t argument) {
    block_device_t *device = vn->private;
    if (!device) return VFS_ERROR_IO;
    block_device_retain(device);
    int64_t result = block_device_request(device, request, argument);
    block_device_release(device);
    return result;
}

static vnode_ops_t block_device_file_ops = {
    .release = block_device_file_release, .read = block_device_file_read, .write = block_device_file_write, .ioctl = block_device_file_ioctl,
    .sync = block_device_file_sync,
};

block_device_t *block_device_file_device(const vnode_t *vnode) {
    return vnode->ops == &block_device_file_ops ? vnode->private : NULL;
}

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
    // Open descriptors must never follow a recycled block device slot.
    node->private = NULL;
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
