/* kernel/driver_compatibility/linux/kernel_bridge_files.c — Linux files behind OcarinaOs descriptors, device nodes and mappings (see docs/drivers/linux-driver-compatibility.md, "Files and device nodes"). */
#include "driver_compatibility/linux/kernel_bridge.h"
#include "vfs/vfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "lib/memory.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/linux_uapi.h"
#include "device/device.h"
#include "hal/bus/pci.h"
#include "hal/platform/serial.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"

#define DRM_MAJOR         226
#define DRM_RENDER_MINOR  128
#define DEVICE_PATH_MAX   64
#define DEVICE_ROOT_MODE  0600   /* devtmpfs's mode for nodes udev has no rule for */
#define CLASS_NAME_LENGTH 16
#define MAPPING_PAGE_BYTES 4096ULL

/* Implemented by the shim (file.c, mapping.c); weak, because the default kernel links the bridge without the shim. */
#pragma weak linux_compatibility_character_open
#pragma weak linux_compatibility_file_poll
#pragma weak linux_compatibility_file_ioctl
#pragma weak linux_compatibility_file_read
#pragma weak linux_compatibility_file_write
#pragma weak linux_compatibility_file_get
#pragma weak linux_compatibility_file_put
#pragma weak linux_compatibility_file_poll_queue
#pragma weak linux_compatibility_file_mmap
#pragma weak linux_compatibility_mapping_page
#pragma weak linux_compatibility_mapping_close
#pragma weak linux_compatibility_attribute_show
#pragma weak linux_compatibility_attribute_store

/* The kernel's side of one Linux file: the node its descriptors refer to and the queue poll sleeps on. */
typedef struct {
    vnode_t            vnode;
    linux_wait_queue_t poll_queue;
    void              *file;          /* the Linux struct file; one reference */
} linux_file_t;

/* One mmap of a Linux file; the shim's mapping holds the driver's state (vm_area_struct). */
typedef struct {
    vnode_t  vnode;
    void    *mapping;
} linux_mapping_t;

/* ── Mappings ─────────────────────────────────────────────────────────── */

static void mapping_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode)) return;
    linux_mapping_t *mapping = vnode->private;
    linux_compatibility_mapping_close(mapping->mapping);
    kfree(mapping);
}

/* Host memory behind a BAR is no PMM page, so it carries no reference, as native GEM host blobs do. */
static uint64_t mapping_page(vnode_t *vnode, uint64_t page_index) {
    linux_mapping_t *mapping = vnode->private;
    uint64_t physical = linux_compatibility_mapping_page(mapping->mapping, page_index);
    uint64_t frame = physical & VMM_ADDRESS_MASK;   // the low bits are the driver's memory type
    if (frame && pmm_page_tag(frame) != MEMORY_TAG_COUNT && !pmm_page_reference(frame)) return 0;
    return physical;
}

static vnode_ops_t mapping_operations = { .release = mapping_release, .page = mapping_page };

/* The driver's mmap runs now; its pages come in through page faults (vm_operations_struct.fault). */
static vnode_t *linux_file_mmap_redirect(open_file_t *open_file, uint64_t *offset, uint64_t length, int *error) {
    linux_file_t *file = open_file->private_data;
    linux_mapping_t *mapping = heap_allocate(sizeof(*mapping), MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!mapping) { *error = -ENOMEM; return NULL; }
    memory_zero(mapping, sizeof(*mapping));
    *error = linux_compatibility_file_mmap(file->file, *offset, length, &mapping->mapping);
    if (*error) { kfree(mapping); return NULL; }
    mapping->vnode.type = VFS_TYPE_CHR;
    mapping->vnode.ops = &mapping_operations;
    mapping->vnode.private = mapping;
    mapping->vnode.size = (length + MAPPING_PAGE_BYTES - 1) & ~(MAPPING_PAGE_BYTES - 1);
    mapping->vnode.reference_count = 1;
    *offset = 0;
    return &mapping->vnode;
}

/* ── Open files ───────────────────────────────────────────────────────── */

static int64_t linux_file_read(open_file_t *open_file, void *buffer, uint64_t count) {
    linux_file_t *file = open_file->private_data;
    return linux_compatibility_file_read(file->file, buffer, count, file_nonblocking(open_file));
}

static int64_t linux_file_write(open_file_t *open_file, const void *buffer, uint64_t count) {
    linux_file_t *file = open_file->private_data;
    return linux_compatibility_file_write(file->file, buffer, count, file_nonblocking(open_file));
}

static int linux_file_poll(open_file_t *open_file, poll_table_t *table) {
    linux_file_t *file = open_file->private_data;
    poll_wait(table, &file->poll_queue);
    return (int)linux_compatibility_file_poll(file->file);
}

static int64_t linux_file_ioctl(open_file_t *open_file, uint64_t request, uint64_t argument) {
    linux_file_t *file = open_file->private_data;
    return linux_compatibility_file_ioctl(file->file, (uint32_t)request, argument);
}

/* Every Linux entry point takes the Linux lock (linux_compatibility_call_enter), so the files need no kernel lock. */
/* A device node's open file holds its own reference on the Linux file's node. */
static void character_file_release(open_file_t *open_file) {
    vnode_release(&((linux_file_t *)open_file->private_data)->vnode);
    vnode_file_release(open_file);
}

static const file_operations_t character_file_operations = {
    .read = linux_file_read, .write = linux_file_write, .poll = linux_file_poll, .ioctl = linux_file_ioctl,
    .release = character_file_release, .lock_free = 1, .whole_vectors = 1,
};
/* The same calls for a node whose driver reaches code that still relies on the kernel lock. */
static const file_operations_t kernel_locked_character_file_operations = {
    .read = linux_file_read, .write = linux_file_write, .poll = linux_file_poll, .ioctl = linux_file_ioctl,
    .release = character_file_release, .whole_vectors = 1,
};
static const file_operations_t anonymous_file_operations = {
    .read = linux_file_read, .write = linux_file_write, .poll = linux_file_poll, .ioctl = linux_file_ioctl,
    .release = vnode_file_release, .lock_free = 1, .whole_vectors = 1,
};

/* Last reference to the node: under the Linux lock, so a descriptor install that finds the wrapper revives it instead. */
static void file_node_release(vnode_t *vnode) {
    linux_file_t *file = vnode->private;
    int held = linux_compatibility_lock_held();   // Linux code may drop the last descriptor itself
    if (!held) linux_compatibility_lock_acquire();
    int last = vnode_release_finish(vnode);
    if (last) {
        *linux_compatibility_file_poll_queue(file->file) = NULL;
        linux_compatibility_file_put(file->file);
    }
    if (!held) linux_compatibility_lock_release();
    if (!last) return;
    linux_wait_queue_destroy(&file->poll_queue);
    kfree(file);
}

static int anonymous_file_open(vnode_t *vnode, open_file_t *open_file) {
    open_file->operations = &anonymous_file_operations;
    open_file->private_data = vnode->private;
    return 0;
}

static vnode_ops_t anonymous_node_operations = {
    .open = anonymous_file_open, .release = file_node_release, .mmap_redirect = linux_file_mmap_redirect,
};

static linux_file_t *file_of_poll_queue(void *queue) {
    return queue ? (linux_file_t *)((char *)queue - __builtin_offsetof(linux_file_t, poll_queue)) : NULL;
}

/* The kernel object of a Linux file, made on its first descriptor; it takes over one Linux reference. */
static linux_file_t *file_wrap(void *linux_file) {
    linux_file_t *file = heap_allocate(sizeof(*file), MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!file) return NULL;
    memory_zero(file, sizeof(*file));
    file->file = linux_file;
    file->vnode.type = VFS_TYPE_CHR;
    file->vnode.ops = &anonymous_node_operations;
    file->vnode.private = file;
    *linux_compatibility_file_poll_queue(linux_file) = &file->poll_queue;
    return file;
}

/* ── Descriptors (get_unused_fd_flags, fd_install, fget) ──────────────── */

static int64_t placeholder_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    (void)file; (void)request; (void)argument;
    return -EBADF;
}

/* What a reserved descriptor holds until fd_install replaces it. */
static const file_operations_t placeholder_operations = { .ioctl = placeholder_ioctl };

/* The table is referenced: close_range may unshare it while a lock-free ioctl runs. */
int linux_compatibility_descriptor_reserve(int close_on_exec) {
    fd_table_t *table = fd_table_current_reference();
    if (!table) return -EBADF;
    open_file_t *placeholder = open_file_create(&placeholder_operations, O_RDONLY, VFS_TYPE_CHR);
    int descriptor = placeholder ? fd_install(table, placeholder, 0, close_on_exec) : -ENOMEM;
    fd_table_release(table);
    return descriptor;
}

void linux_compatibility_descriptor_unreserve(int descriptor) {
    fd_table_t *table = fd_table_current_reference();
    if (!table) return;
    fd_close(table, descriptor);
    fd_table_release(table);
}

/* fd_install consumes the caller's Linux reference; a file that already has its node keeps the one that node holds. */
void linux_compatibility_descriptor_install(int descriptor, void *linux_file, unsigned int status_flags) {
    fd_table_t *table = fd_table_current_reference();
    linux_file_t *file = file_of_poll_queue(*linux_compatibility_file_poll_queue(linux_file));
    if (file) linux_compatibility_file_put(linux_file);
    else file = file_wrap(linux_file);
    open_file_t *open_file = NULL;
    if (!file || !table || open_file_from_vnode(&file->vnode, "anon_inode:[linux]", status_flags, &open_file) < 0) {
        if (table) fd_close(table, descriptor);
    } else {
        fd_install_at(table, descriptor, open_file, fd_close_on_exec_get(table, descriptor));
        open_file_release(open_file);
    }
    if (table) fd_table_release(table);
}

/* fget: the Linux file behind a descriptor, with a new Linux reference; NULL for other files. */
void *linux_compatibility_descriptor_file(int descriptor) {
    open_file_t *open_file = linux_current_process() ? fd_get_current_reference(descriptor) : NULL;
    if (!open_file) return NULL;
    void *linux_file = NULL;
    if (open_file->operations == &anonymous_file_operations || open_file->operations == &character_file_operations ||
        open_file->operations == &kernel_locked_character_file_operations) {
        linux_file = ((linux_file_t *)open_file->private_data)->file;
        linux_compatibility_file_get(linux_file);
    }
    open_file_release(open_file);
    return linux_file;
}

/* ── Device nodes (devtmpfs) ──────────────────────────────────────────── */

static int character_file_attach(vnode_t *vnode, open_file_t *open_file, const file_operations_t *operations) {
    uint32_t device = vnode->represented_device;
    void *linux_file = NULL;
    int error = linux_compatibility_character_open(vfs_device_major(device), vfs_device_minor(device),
                                                   open_file->status_flags, &linux_file);
    if (error) return error;
    linux_file_t *file = file_wrap(linux_file);
    if (!file) { linux_compatibility_file_put(linux_file); return -ENOMEM; }
    vnode_retain(&file->vnode);
    open_file->operations = operations;
    open_file->private_data = file;
    return 0;
}

static int character_node_open(vnode_t *vnode, open_file_t *open_file) {
    return character_file_attach(vnode, open_file, &character_file_operations);
}

static int kernel_locked_character_node_open(vnode_t *vnode, open_file_t *open_file) {
    return character_file_attach(vnode, open_file, &kernel_locked_character_file_operations);
}

static vnode_ops_t character_node_operations = { .open = character_node_open, .mmap_redirect = linux_file_mmap_redirect };
static vnode_ops_t kernel_locked_character_node_operations = {
    .open = kernel_locked_character_node_open, .mmap_redirect = linux_file_mmap_redirect,
};

/* Directory of name under /dev ("dri/card0" -> /dev/dri), made when create is set; *leaf points at the last component. */
static vnode_t *node_directory(vnode_t *directory, const char *name, const char **leaf, int create) {
    char component[DEVICE_PATH_MAX];
    uint64_t length = 0;
    for (const char *cursor = name; *cursor; cursor++) {
        if (*cursor != '/') {
            if (++length >= sizeof(component)) return NULL;
            continue;
        }
        memory_copy(component, cursor - length, length);
        component[length] = 0;
        vnode_t *child = ramfs_child(directory, component);
        directory = child || !create ? child : ramfs_mkdir(directory, component);
        if (!directory) return NULL;
        length = 0;
    }
    *leaf = name + string_length(name) - length;
    return directory;
}

/* udev's rules for DRM nodes: render nodes for everyone in the render group, primary nodes for the video group. */
static void node_access_set(vnode_t *node, uint32_t major, uint32_t minor) {
    if (major == DRM_MAJOR && minor >= DRM_RENDER_MINOR) ramfs_set_access(node, DEVICE_WORLD_MODE, DEVICE_GROUP_RENDER);
    else if (major == DRM_MAJOR) ramfs_set_access(node, DEVICE_GROUP_MODE, DEVICE_GROUP_VIDEO);
    else ramfs_set_access(node, DEVICE_ROOT_MODE, 0);
}

/* A Linux class as the driver model sees it; few exist (drm, sound...), so a list is enough. */
typedef struct linux_device_class {
    device_class_t             class;
    struct linux_device_class *next;
    char                       name[CLASS_NAME_LENGTH];
    char                       node_directory[CLASS_NAME_LENGTH];
} linux_device_class_t;

typedef struct linux_device_node linux_device_node_t;

/* One Linux attribute file: the sysfs attribute and what its show and store hand back to the shim. */
typedef struct {
    sysfs_attribute_t    attribute;
    linux_device_node_t *node;
    void                *linux_attribute;
} linux_attribute_file_t;

/* One Linux device: its /dev path and, with a class, its sysfs device (libdrm walks /sys/dev/char to the PCI device). */
struct linux_device_node {
    device_t               device;
    char                   path[DEVICE_PATH_MAX];   /* empty when the device has no /dev node */
    void                  *linux_device;
    uint32_t               file_count;
    linux_attribute_file_t files[];
};

static linux_device_class_t *device_classes;

static void text_copy(char *destination, const char *source, uint64_t length, uint64_t size) {
    length = length < size - 1 ? length : size - 1;
    memory_copy(destination, source, length);
    destination[length] = 0;
}

/* Called from Linux device_add, which the Linux lock serializes, so the list needs no lock of its own. */
static const device_class_t *device_class_find(const char *name, const char *path, const char *leaf) {
    for (linux_device_class_t *class = device_classes; class; class = class->next)
        if (text_equal(class->name, name)) return &class->class;
    linux_device_class_t *class = heap_allocate(sizeof(*class), MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!class) return NULL;
    memory_set(class, 0, sizeof(*class));
    text_copy(class->name, name, string_length(name), sizeof(class->name));
    class->class.name = class->name;
    if (leaf != path) {
        text_copy(class->node_directory, path, (uint64_t)(leaf - path - 1), sizeof(class->node_directory));
        class->class.node_directory = class->node_directory;
    }
    class->next = device_classes;
    device_classes = class;
    return &class->class;
}

static void device_node_release(device_t *device) { kfree(device); }

/* One show (text set) or store under the Linux lock; device_del clears linux_device under it before Linux frees the device. */
static long linux_attribute_run(linux_attribute_file_t *file, text_t *text, const char *buffer, uint64_t length) {
    device_retain(&file->node->device);
    int locked = !linux_compatibility_lock_held();   // the boot self-test reads its own attributes from Linux code
    if (locked) linux_compatibility_lock_acquire();
    void *device = file->node->linux_device;
    long result = !device ? -ENODEV
                : text ? linux_compatibility_attribute_show(device, file->linux_attribute, text->buffer + text->length,
                                                            text->capacity - text->length - 1)
                : linux_compatibility_attribute_store(device, file->linux_attribute, buffer, length);
    if (locked) linux_compatibility_lock_release();
    device_release(&file->node->device);
    return result;
}

static int linux_attribute_show(void *object, text_t *text) {
    long length = linux_attribute_run(object, text, NULL, 0);
    if (length < 0) return (int)length;
    text->length += (uint32_t)length;
    text->buffer[text->length] = 0;
    return 0;
}

static int linux_attribute_store(void *object, const char *buffer, uint64_t length) {
    long result = linux_attribute_run(object, NULL, buffer, length);
    return result < 0 ? (int)result : 0;
}

static void attribute_files_add(linux_device_node_t *node, const linux_compatibility_device_node_t *description) {
    for (uint32_t index = 0; index < description->attribute_count; index++) {
        const linux_compatibility_attribute_t *source = &description->attributes[index];
        linux_attribute_file_t *file = &node->files[node->file_count];
        file->attribute = (sysfs_attribute_t){
            .name = source->name, .permissions = (uint16_t)source->mode,
            .show = source->mode & SYSFS_READ_ONLY ? linux_attribute_show : NULL,
            .store = source->mode & SYSFS_WRITE_ONLY ? linux_attribute_store : NULL,
        };
        file->node = node;
        file->linux_attribute = source->attribute;
        if (sysfs_attribute_add(node->device.sysfs_directory, &file->attribute, file, &node->device.bindings)) node->file_count++;
    }
}

static void sysfs_device_add(linux_device_node_t *node, const linux_compatibility_device_node_t *description, const char *leaf) {
    const pci_device_t *pci = description->pci_index >= 0 ? pci_device_at(description->pci_index) : NULL;
    node->device.class = description->class_name ? device_class_find(description->class_name, description->path, leaf) : NULL;
    if (!node->device.class) return;
    const char *name = description->name ? description->name : leaf;
    text_copy(node->device.name, name, string_length(name), sizeof(node->device.name));
    node->device.parent = pci ? pci->driver_model_device : NULL;
    node->device.device_number = description->path ? vfs_device_encode(description->major, description->minor) : 0;
    node->device.release = device_node_release;
    if (!device_add(&node->device)) { serial_puts("[linux] a device has no sysfs entry\n"); return; }
    attribute_files_add(node, description);
}

/* /dev/<path> for the device's number; 0 when the node cannot be made. */
static int device_file_create(linux_device_node_t *node, const linux_compatibility_device_node_t *description, const char **leaf) {
    vnode_t *device_directory;
    if (vfs_lookup("/dev", &device_directory) != 0) return 0;
    text_copy(node->path, description->path, string_length(description->path), sizeof(node->path));
    *leaf = node->path;
    vnode_t *directory = node_directory(device_directory, node->path, leaf, 1);
    vnode_ops_t *operations = description->kernel_locked ? &kernel_locked_character_node_operations : &character_node_operations;
    vnode_t *file = directory ? ramfs_create_node(directory, *leaf, VFS_TYPE_CHR, operations, NULL) : NULL;
    vnode_release(device_directory);
    if (!file) return 0;
    file->represented_device = vfs_device_encode(description->major, description->minor);
    node_access_set(file, description->major, description->minor);
    return 1;
}

void *linux_compatibility_device_node_create(const linux_compatibility_device_node_t *description) {
    uint64_t size = sizeof(linux_device_node_t) + description->attribute_count * sizeof(linux_attribute_file_t);
    linux_device_node_t *node = heap_allocate(size, MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!node) return NULL;
    memory_set(node, 0, size);
    node->linux_device = description->device;
    const char *leaf = NULL;
    if (description->path && !device_file_create(node, description, &leaf)) { kfree(node); return NULL; }
    sysfs_device_add(node, description, leaf);
    if (!node->path[0] && !node->device.registered) { kfree(node); return NULL; }
    if (description->native_backlight) acpi_video_native_backlight_registered();
    return node;
}

void linux_compatibility_device_node_remove(void *handle) {
    linux_device_node_t *node = handle;
    vnode_t *device_directory;
    node->linux_device = NULL;   // under the Linux lock, as Linux's device_del runs
    if (node->path[0] && vfs_lookup("/dev", &device_directory) == 0) {
        const char *leaf = node->path;
        vnode_t *directory = node_directory(device_directory, node->path, &leaf, 0);
        if (directory) ramfs_remove(directory, leaf);
        vnode_release(device_directory);
    }
    if (node->device.registered) device_remove(&node->device);
    else kfree(node);
}

long linux_compatibility_sysfs_read(const char *path, char *buffer, unsigned long size) {
    vnode_t *file;
    if (vfs_lookup(path, &file) != 0) return -ENOENT;
    int64_t result = vfs_read(file, buffer, 0, size);
    vnode_release(file);
    return result;
}

long linux_compatibility_sysfs_write(const char *path, const char *text, unsigned long length) {
    vnode_t *file;
    if (vfs_lookup(path, &file) != 0) return -ENOENT;
    int64_t result = vfs_write(file, text, 0, length);
    vnode_release(file);
    return result;
}
