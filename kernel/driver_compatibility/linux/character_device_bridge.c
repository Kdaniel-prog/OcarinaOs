/* kernel/driver_compatibility/linux/character_device_bridge.c — /dev nodes of Linux misc devices in the driver shim (/dev/vhci, /dev/uhid): every open gets the device's own Linux file (see docs/drivers/bluetooth.md). */
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/linux_uapi.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/cache/dentry.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "device_bridge.h"

#define DRIVER_CHARACTER_MODE 0600   /* Linux creates vhci and uhid for root only */
#define DRIVER_CHARACTER_PATH_MAXIMUM 64

/* Implemented by the shim; absent from the default kernel, which never registers such a node. */
#pragma weak linux_compatibility_character_open
#pragma weak linux_compatibility_character_read
#pragma weak linux_compatibility_character_write
#pragma weak linux_compatibility_character_poll
#pragma weak linux_compatibility_character_ioctl
#pragma weak linux_compatibility_character_release

/* One registered node; the vnode's private data. */
typedef struct {
    void *device;                                /* the shim's miscdevice */
    int   lock_free;
    char  path[DRIVER_CHARACTER_PATH_MAXIMUM];   /* /dev/<name>, for the unlink */
} driver_character_node_t;

typedef struct {
    void              *linux_file;
    linux_wait_queue_t queue;   /* woken by the Linux file's wait queues */
} driver_character_file_t;

static driver_character_file_t *character_file_of(open_file_t *file) { return file->private_data; }

/* Read and write block inside the Linux driver, which honours O_NONBLOCK itself. */
static int64_t character_read(open_file_t *file, void *buffer, uint64_t count) {
    return linux_compatibility_character_read(character_file_of(file)->linux_file, buffer, count);
}

static int64_t character_write(open_file_t *file, const void *buffer, uint64_t count) {
    return linux_compatibility_character_write(character_file_of(file)->linux_file, buffer, count);
}

static int character_poll(open_file_t *file, poll_table_t *table) {
    driver_character_file_t *character = character_file_of(file);
    poll_wait(table, &character->queue);
    return (int)linux_compatibility_character_poll(character->linux_file);
}

static int64_t character_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return linux_compatibility_character_ioctl(character_file_of(file)->linux_file, (unsigned int)request, argument);
}

static void character_release(open_file_t *file) {
    driver_character_file_t *character = character_file_of(file);
    linux_compatibility_character_release(character->linux_file);
    linux_wait_queue_destroy(&character->queue);
    kfree(character);
    vnode_file_release(file);
}

static const file_operations_t character_file_operations = {
    .read = character_read, .write = character_write, .poll = character_poll, .ioctl = character_ioctl,
    .release = character_release, .whole_vectors = 1,
};

/* The same calls, for a device whose read, write and poll paths the shim lock alone guards. */
static const file_operations_t lock_free_character_file_operations = {
    .read = character_read, .write = character_write, .poll = character_poll, .ioctl = character_ioctl,
    .release = character_release, .lock_free = 1, .whole_vectors = 1,
};

static int character_open(vnode_t *vnode, open_file_t *file) {
    const driver_character_node_t *node = vnode->private;
    driver_character_file_t *character = kmalloc(sizeof(driver_character_file_t));
    if (!character) return -ENOMEM;
    memory_set(character, 0, sizeof(*character));
    int result = linux_compatibility_character_open(node->device, (int)(file->status_flags & O_NONBLOCK),
                                                    &character->queue, &character->linux_file);
    if (result < 0) { kfree(character); return result; }
    file->operations = node->lock_free ? &lock_free_character_file_operations : &character_file_operations;
    file->private_data = character;
    return 0;
}

static vnode_ops_t character_node_operations = { .open = character_open };

void *linux_compatibility_character_register(const linux_compatibility_character_node_t *description, void *device) {
    driver_character_node_t *node = kmalloc(sizeof(driver_character_node_t));
    vnode_t *directory;
    if (!node) return NULL;
    memory_set(node, 0, sizeof(*node));
    node->device = device;
    node->lock_free = description->lock_free;
    memory_copy(node->path, "/dev/", 5);
    for (int index = 0; description->name[index] && index < DRIVER_CHARACTER_PATH_MAXIMUM - 6; index++)
        node->path[5 + index] = description->name[index];
    if (vfs_lookup("/dev", &directory) != 0) { kfree(node); return NULL; }
    vnode_t *vnode = ramfs_set_access(ramfs_create_node(directory, description->name, VFS_TYPE_CHR,
                                                        &character_node_operations, node), DRIVER_CHARACTER_MODE, 0);
    vnode_release(directory);
    if (!vnode) { kfree(node); return NULL; }
    vnode->represented_device = vfs_device_encode(description->major, description->minor);
    return node;
}

void linux_compatibility_character_unregister(void *registration) {
    driver_character_node_t *node = registration;
    vfs_unlink(node->path, 0);
    kfree(node);
}
