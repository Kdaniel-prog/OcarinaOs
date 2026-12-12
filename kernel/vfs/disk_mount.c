/* kernel/vfs/disk_mount.c — creates the block device nodes and mounts every recognised volume at /mnt/<device>. */
#include "disk_mount.h"
#include "block_device_files.h"
#include "vfs.h"
#include "ramfs.h"
#include "ext2.h"
#include "exfat.h"
#include "ntfs.h"
#include "fat.h"
#include "platform/serial.h"
#include <stddef.h>

#define MOUNT_DIRECTORY      "/mnt/"
#define MOUNT_PATH_MAXIMUM   (sizeof(MOUNT_DIRECTORY) + BLOCK_DEVICE_NAME_LENGTH)

typedef vnode_t *(*filesystem_probe_t)(block_device_t *device);

static const filesystem_probe_t probes[] = { ext2_mount, exfat_mount, ntfs_mount, fat_mount };

static void mount_device(vnode_t *mount_directory, block_device_t *device) {
    for (uint64_t index = 0; index < sizeof(probes) / sizeof(probes[0]); index++) {
        vnode_t *root = probes[index](device);
        if (!root) continue;
        char path[MOUNT_PATH_MAXIMUM] = MOUNT_DIRECTORY;
        int length = sizeof(MOUNT_DIRECTORY) - 1;
        for (int character = 0; device->name[character]; character++) path[length++] = device->name[character];
        path[length] = '\0';
        if (!ramfs_mkdir(mount_directory, device->name) || vfs_mount(path, root) < 0)
            serial_puts("[VFS] cannot create the mount point\n");
        else
            device->mounted = 1;
        return;
    }
}

void disk_mount_all(void) {
    block_device_files_create();
    vnode_t *mount_directory = ramfs_mkdir(ramfs_root(), "mnt");
    if (!mount_directory) return;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && !device->partition_count) mount_device(mount_directory, device);
    }
}
