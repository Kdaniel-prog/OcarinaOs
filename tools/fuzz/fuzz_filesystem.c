/* tools/fuzz/fuzz_filesystem.c — libFuzzer target: the input is a whole disk; mount it with MOUNT_FUNCTION, walk the tree, read files and links. */
#include "host_kernel.h"
#include "memory_disk.h"
#include "vfs/vfs.h"
#include MOUNT_HEADER

#define WALK_DEPTH_MAXIMUM   4
#define WALK_ENTRIES_MAXIMUM 64
#define READ_BYTES_MAXIMUM   65536
#define VOLUME_BYTES         (32u * 1024 * 1024)   /* the size of the seed volumes: the input is their start, the rest reads as zeros */

static void walk(vnode_t *directory, int depth, int *budget) {
    vfs_directory_entry_t entry;
    uint64_t cursor = 0;
    while (*budget > 0 && directory->ops->readdir && directory->ops->readdir(directory, &cursor, &entry) == 1) {
        (*budget)--;
        vnode_t *node = NULL;
        if (!directory->ops->lookup || directory->ops->lookup(directory, entry.name, &node) != 0 || !node) continue;
        static uint8_t buffer[READ_BYTES_MAXIMUM];
        char target[VFS_PATH_MAX];
        if ((node->type & VFS_TYPE_MASK) == VFS_TYPE_REG && node->ops->read) node->ops->read(node, buffer, 0, sizeof(buffer));
        if ((node->type & VFS_TYPE_MASK) == VFS_TYPE_LNK && node->ops->readlink) node->ops->readlink(node, target, sizeof(target));
        if ((node->type & VFS_TYPE_MASK) == VFS_TYPE_DIR && depth < WALK_DEPTH_MAXIMUM) walk(node, depth + 1, budget);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    block_device_t *disk = memory_disk_register(data, size, VOLUME_BYTES);
    if (!disk) return 0;
    vnode_t *root = MOUNT_FUNCTION(disk);
    int budget = WALK_ENTRIES_MAXIMUM;
    if (root) walk(root, 0, &budget);
    memory_disk_unregister(disk);
    host_heap_release_all();
    return 0;
}
