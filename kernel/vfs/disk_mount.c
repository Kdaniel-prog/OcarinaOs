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

typedef struct { filesystem_probe_t probe; const char *type; uint32_t magic; } filesystem_kind_t;
static const filesystem_kind_t kinds[] = {
    { ext2_mount, "ext4", 0xEF53 }, { exfat_mount, "exfat", 0x2011BAB0 },
    { ntfs_mount, "ntfs", 0x5346544E }, { fat_mount, "vfat", 0x4D44 },
};

static vnode_t *probe(block_device_t *device, const filesystem_kind_t **kind) {
    for (uint64_t index = 0; index < sizeof(kinds) / sizeof(kinds[0]); index++) {
        vnode_t *root = kinds[index].probe(device);
        if (root) { *kind = &kinds[index]; return root; }
    }
    return NULL;
}

vnode_t *disk_mount_probe(block_device_t *device) {
    const filesystem_kind_t *kind;
    return probe(device, &kind);
}

static void mount_device(vnode_t *mount_directory, block_device_t *device) {
    const filesystem_kind_t *kind;
    vnode_t *root = probe(device, &kind);
    if (root) {
        char path[MOUNT_PATH_MAXIMUM] = MOUNT_DIRECTORY;
        int length = sizeof(MOUNT_DIRECTORY) - 1;
        for (int character = 0; device->name[character]; character++) path[length++] = device->name[character];
        path[length] = '\0';
        if (!ramfs_mkdir(mount_directory, device->name) || vfs_mount(path, root) < 0)
            serial_puts("[VFS] cannot create the mount point\n");
        else {
            vfs_mount_describe(root, kind->type, kind->magic);
            device->mounted = 1;
        }
        return;
    }
}

void disk_mount_all(void) {
    block_device_files_create();
    vnode_t *mount_directory;
    if (vfs_lookup("/mnt", &mount_directory) < 0) return;
    for (int index = 0; index < block_device_count(); index++) {
        block_device_t *device = block_device_at(index);
        if (device && !device->partition_count && !device->mounted) mount_device(mount_directory, device);
    }
    vnode_release(mount_directory);
}
