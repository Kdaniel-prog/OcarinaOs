/* kernel/vfs/mount/disk_mount.c — creates the block device nodes and mounts every recognised volume at /mnt/<device>. */
#include "disk_mount.h"
#include "vfs/block_device/block_device_files.h"
#include "vfs/vfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/disk_filesystems/ext4/ext2.h"
#include "vfs/disk_filesystems/exfat/exfat.h"
#include "vfs/disk_filesystems/ntfs/ntfs.h"
#include "vfs/disk_filesystems/fat/fat.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define MOUNT_DIRECTORY      "/mnt/"
#define MOUNT_PATH_MAXIMUM   (sizeof(MOUNT_DIRECTORY) + BLOCK_DEVICE_NAME_LENGTH)

typedef vnode_t *(*filesystem_probe_t)(block_device_t *device);

typedef struct { filesystem_probe_t probe; const char *type; uint32_t magic; } filesystem_kind_t;
static const filesystem_kind_t kinds[] = {
    { ext2_mount, "ext4", 0xEF53 }, { exfat_mount, "exfat", 0x2011BAB0 },
    { ntfs_mount, "ntfs", 0x5346544E }, { fat_mount, "vfat", 0x4D44 },
};

/* Tries each filesystem; a mounted one keeps the device reference, so an unplugged disk's slot can never lead it to a new disk. */
static int disk_mount_probe(block_device_t *device, const char *path, vnode_t *parent) {
    for (uint64_t index = 0; index < sizeof(kinds) / sizeof(kinds[0]); index++) {
        vnode_t *root = kinds[index].probe(device);
        if (!root) continue;
        if (parent && !ramfs_mkdir(parent, device->name)) return VFS_ERROR_NO_MEMORY;
        int result = vfs_mount(path, root);
        if (result < 0) return result;
        vfs_mount_describe(root, kinds[index].type, kinds[index].magic);
        root->mount->device = device;
        return 0;
    }
    return VFS_ERROR_INVALID;
}

int disk_mount_at(block_device_t *device, const char *path, vnode_t *parent) {
    if (device->removed) return VFS_ERROR_IO;
    if (!block_device_claim(device)) return VFS_ERROR_BUSY;
    block_device_retain(device);
    int result = disk_mount_probe(device, path, parent);
    if (result < 0) {
        block_device_release(device);
        block_device_unclaim(device);
    }
    return result;
}

int disk_unmount(const char *path) {
    block_device_t *device = NULL;
    int result = vfs_unmount(path, &device);
    if (result < 0 || !device) return result;
    block_device_unclaim(device);
    block_device_release(device);
    return 0;
}

static void mount_device(vnode_t *mount_directory, block_device_t *device) {
    char path[MOUNT_PATH_MAXIMUM] = MOUNT_DIRECTORY;
    int length = sizeof(MOUNT_DIRECTORY) - 1;
    for (int character = 0; device->name[character]; character++) path[length++] = device->name[character];
    path[length] = '\0';
    int result = disk_mount_at(device, path, mount_directory);
    if (result < 0 && result != VFS_ERROR_INVALID) serial_puts("[VFS] cannot create the mount point\n");
}

void disk_mount_all(void) {
    block_device_files_create();
    vnode_t *mount_directory;
    if (vfs_lookup("/mnt", &mount_directory) < 0) return;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && !device->first_partition && !device->mounted) mount_device(mount_directory, device);
    }
    vnode_release(mount_directory);
}
