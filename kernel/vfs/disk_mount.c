#include "disk_mount.h"
#include "vfs.h"
#include "ramfs.h"
#include "ext2.h"
#include "fat.h"
#include "platform/serial.h"
#include <stddef.h>

#define DEVICE_LETTERS   8
#define MOUNT_PATH_MAX   (sizeof("/mnt/") + BLOCK_DEVICE_NAME_LENGTH)

typedef vnode_t *(*filesystem_probe_t)(block_device_t *device);

static const filesystem_probe_t probes[] = { ext2_mount, fat_mount };
static const char *const device_prefixes[] = { "sd", "vd" };

static void mount_device(vnode_t *mount_directory, block_device_t *device) {
    for (uint64_t index = 0; index < sizeof(probes) / sizeof(probes[0]); index++) {
        vnode_t *root = probes[index](device);
        if (!root) continue;
        char path[MOUNT_PATH_MAX] = "/mnt/";
        int length = 5;
        for (int character = 0; device->name[character]; character++) path[length++] = device->name[character];
        path[length] = '\0';
        if (!ramfs_mkdir(mount_directory, device->name) || vfs_mount(path, root) < 0)
            serial_puts("[VFS] cannot create the mount point\n");
        return;
    }
}

void disk_mount_all(void) {
    vnode_t *mount_directory = ramfs_mkdir(ramfs_root(), "mnt");
    if (!mount_directory) return;
    for (uint64_t prefix = 0; prefix < sizeof(device_prefixes) / sizeof(device_prefixes[0]); prefix++) {
        for (char letter = 'a'; letter < 'a' + DEVICE_LETTERS; letter++) {
            char name[BLOCK_DEVICE_NAME_LENGTH] = { device_prefixes[prefix][0], device_prefixes[prefix][1], letter, '\0' };
            block_device_t *device = block_device_find(name);
            if (device) mount_device(mount_directory, device);
        }
    }
}
