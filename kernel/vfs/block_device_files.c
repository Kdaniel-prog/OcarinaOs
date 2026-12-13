/* kernel/vfs/block_device_files.c — /dev/sdX, /dev/sdXN, /dev/nvme0n1pN nodes with the Linux block ioctls. */
#include "block_device_files.h"
#include "ramfs.h"
#include "linux/task.h"
#include "mm/heap.h"
#include <stddef.h>

#define BLOCK_IOCTL_REREAD_PARTITIONS   0x125F   /* BLKRRPART */
#define BLOCK_IOCTL_SIZE_IN_512_SECTORS 0x1260   /* BLKGETSIZE */
#define BLOCK_IOCTL_FLUSH_BUFFERS       0x1261   /* BLKFLSBUF */
#define BLOCK_IOCTL_LOGICAL_SECTOR_SIZE 0x1268   /* BLKSSZGET */
#define BLOCK_IOCTL_PHYSICAL_SECTOR_SIZE 0x127B  /* BLKPBSZGET */
#define BLOCK_IOCTL_SIZE_IN_BYTES       0x80081272 /* BLKGETSIZE64 */
#define LINUX_SECTOR_SIZE               512
#define ERRNO_BUSY                      16
#define ERRNO_FAULT                     14
#define ERRNO_NOT_TERMINAL              25
#define DEVICE_DIRECTORY                "/dev/"
#define DEVICE_PATH_MAXIMUM             (sizeof(DEVICE_DIRECTORY) + BLOCK_DEVICE_NAME_LENGTH)
#define BLOCK_FILE_PERMISSIONS          0660

static vnode_ops_t block_device_file_ops;

static void copy_bytes(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

/* Moves length bytes at a byte offset, reading whole sectors and writing back the partial ones. */
static int64_t block_device_file_transfer(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length, int writing) {
    block_device_t *device = vn->private;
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
            copy_bytes(sector + in_sector, (uint8_t *)buffer + done, chunk);
            if (block_write(device, sector_number, 1, sector) < 0) { result = VFS_ERROR_IO; break; }
        } else {
            copy_bytes((uint8_t *)buffer + done, sector + in_sector, chunk);
        }
        done += chunk;
    }
    kfree(sector);
    return done ? (int64_t)done : result;
}

static int64_t block_device_file_read(vnode_t *vn, void *buffer, uint64_t offset, uint64_t length) {
    return block_device_file_transfer(vn, buffer, offset, length, 0);
}

static int64_t block_device_file_write(vnode_t *vn, const void *buffer, uint64_t offset, uint64_t length) {
    return block_device_file_transfer(vn, (void *)buffer, offset, length, 1);
}

static int block_device_file_sync(vnode_t *vn) {
    return block_flush(vn->private) < 0 ? VFS_ERROR_IO : 0;
}

/* Partition nodes go away on BLKRRPART; the node is freed once nothing references it. */
static void block_device_file_release(vnode_t *vn) {
    if (vnode_release_finish(vn) && vn->link_count == 0) kfree(vn);
}

static void device_path(char path[DEVICE_PATH_MAXIMUM], const char *name) {
    int length = 0;
    for (const char *prefix = DEVICE_DIRECTORY; *prefix; prefix++) path[length++] = *prefix;
    while (*name) path[length++] = *name++;
    path[length] = '\0';
}

static void remove_partition_files(block_device_t *disk) {
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (!device || device->parent != disk) continue;
        char path[DEVICE_PATH_MAXIMUM];
        device_path(path, device->name);
        vfs_unlink(path, 0);
    }
}

static int64_t reread_partitions(block_device_t *disk) {
    if (disk->parent || disk->mounted) return -ERRNO_BUSY;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && device->parent == disk && device->mounted) return -ERRNO_BUSY;
    }
    remove_partition_files(disk);
    if (block_partitions_rescan(disk) < 0) return -ERRNO_BUSY;
    block_device_files_create();
    return 0;
}

static int64_t store_user_value(uint64_t address, uint64_t value, uint64_t size) {
    if (!user_range_valid(address, size)) return -ERRNO_FAULT;
    copy_bytes((void *)address, &value, size);
    return 0;
}

static int64_t block_device_file_ioctl(vnode_t *vn, uint64_t request, uint64_t argument) {
    block_device_t *device = vn->private;
    switch (request) {
    case BLOCK_IOCTL_SIZE_IN_BYTES:
        return store_user_value(argument, device->sector_count * device->sector_size, sizeof(uint64_t));
    case BLOCK_IOCTL_SIZE_IN_512_SECTORS:
        return store_user_value(argument, device->sector_count * device->sector_size / LINUX_SECTOR_SIZE, sizeof(uint64_t));
    case BLOCK_IOCTL_LOGICAL_SECTOR_SIZE:
    case BLOCK_IOCTL_PHYSICAL_SECTOR_SIZE:
        return store_user_value(argument, device->sector_size, sizeof(uint32_t));
    case BLOCK_IOCTL_FLUSH_BUFFERS:
        return block_flush(device) < 0 ? VFS_ERROR_IO : 0;
    case BLOCK_IOCTL_REREAD_PARTITIONS:
        return reread_partitions(device);
    default:
        return -ERRNO_NOT_TERMINAL;
    }
}

static vnode_ops_t block_device_file_ops = {
    .release = block_device_file_release, .read = block_device_file_read, .write = block_device_file_write, .ioctl = block_device_file_ioctl,
    .sync = block_device_file_sync,
};

void block_device_files_create(void) {
    vnode_t *device_directory;
    if (vfs_lookup(DEVICE_DIRECTORY, &device_directory) < 0) return;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (!device || ramfs_child(device_directory, device->name)) continue;
        vnode_t *node = ramfs_create_node(device_directory, device->name, VFS_TYPE_BLK, &block_device_file_ops, device);
        if (!node) continue;
        node->permissions = BLOCK_FILE_PERMISSIONS;
        node->size = device->sector_count * device->sector_size;
    }
    vnode_release(device_directory);
}
