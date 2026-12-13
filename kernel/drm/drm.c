/* kernel/drm/drm.c — DRM core: device nodes, clients, ioctl dispatch, GEM handles, PRIME, events. See docs/drivers/graphics.md */
#include "drm.h"
#include "drm_private.h"
#include "display/virtio_gpu.h"
#include "vfs/ramfs.h"
#include "vfs/sysfs.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "mm/user_memory.h"
#include "sched/sched.h"
#include "linux/fd.h"
#include "platform/serial.h"
#include <stddef.h>

#define DRM_DRIVER_NAME         "virtio_gpu"
#define DRM_DRIVER_DATE         "0"
#define DRM_DRIVER_DESCRIPTION  "virtio GPU"
#define DRM_DRIVER_MAJOR        0
#define DRM_DRIVER_MINOR        1
#define DRM_DRIVER_PATCHLEVEL   0

#define DRM_NODE_PRIMARY        0
#define DRM_NODE_RENDER         1
#define DRM_MAJOR               226
#define DRM_PRIMARY_MINOR       0
#define DRM_RENDER_MINOR        128
#define DRM_IOCTL_BUFFER_SIZE   256
#define DRM_CURSOR_SIZE         64
#define DRM_MAP_OFFSET_SHIFT    32     /* fake mmap offsets start above 4 GiB, like Linux */
#define TIMER_TICKS_PER_SECOND  100    /* pit_init(100) in kernel/core/main.c */

extern volatile uint64_t tick_count;

typedef int64_t (*drm_ioctl_handler_t)(drm_client_t *client, void *data);
typedef struct {
    uint32_t request;
    drm_ioctl_handler_t handler;
    int render_allowed;
} drm_ioctl_descriptor_t;

static drm_client_t clients[DRM_CLIENT_MAX];
static gem_object_t *objects[DRM_OBJECT_MAX];

/* ── Small helpers ──────────────────────────────────────────────────────── */

void drm_copy(void *destination, const void *source, uint64_t length) {
    uint8_t *to = (uint8_t *)destination;
    const uint8_t *from = (const uint8_t *)source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

void drm_zero(void *destination, uint64_t length) {
    uint8_t *bytes = (uint8_t *)destination;
    for (uint64_t index = 0; index < length; index++) bytes[index] = 0;
}

uint64_t drm_monotonic_microseconds(void) {
    return tick_count * (MICROSECONDS_PER_SECOND / TIMER_TICKS_PER_SECOND);
}

static uint64_t string_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
}

static uint64_t current_process_id(void) {
    thread_t *thread = sched_current();
    return thread && thread->process ? thread->process->pid : 0;
}

/* ── Clients ────────────────────────────────────────────────────────────── */

static drm_client_t *client_find(uint64_t process_id) {
    for (int index = 0; index < DRM_CLIENT_MAX; index++)
        if (clients[index].in_use && clients[index].process_id == process_id) return &clients[index];
    return NULL;
}

static drm_client_t *client_for_current_process(void) {
    uint64_t process_id = current_process_id();
    drm_client_t *client = client_find(process_id);
    if (client) return client;
    for (int index = 0; index < DRM_CLIENT_MAX; index++) {
        if (clients[index].in_use) continue;
        client = &clients[index];
        drm_zero(client, sizeof(*client));
        client->in_use = 1;
        client->process_id = process_id;
        client->context_id = (uint32_t)index + 1;
        return client;
    }
    return NULL;
}

static void client_release(drm_client_t *client) {
    drm_mode_client_release(client);
    for (uint32_t handle = 1; handle <= DRM_HANDLE_MAX; handle++)
        if (client->handles[handle - 1]) drm_handle_close(client, handle);
    if (client->context_created) virtio_gpu_context_destroy(client->context_id);
    client->in_use = 0;
}

int64_t drm_context_ensure(drm_client_t *client) {
    if (client->context_created) return 0;
    if (!virtio_gpu_context_create(client->context_id, client->context_capset_id, "ocarina")) return -ENOMEM;
    client->context_created = 1;
    serial_puts("[DRM] 3D context ");
    serial_put_decimal(client->context_id);
    serial_puts(" created\n");
    return 0;
}

void drm_event_queue(drm_client_t *client, const struct drm_event_vblank *event) {
    if (client->event_count == DRM_EVENT_QUEUE_SIZE) return;
    client->events[(client->event_head + client->event_count) % DRM_EVENT_QUEUE_SIZE] = *event;
    client->event_count++;
    linux_wait_queue_wake(&client->event_queue, POLLIN);
}

/* ── GEM objects and handles ────────────────────────────────────────────── */

static uint64_t dma_buf_mmap_physical(vnode_t *vnode, uint64_t offset, uint64_t *size);

/* While anything references the dma-buf node (open files, mappings) it holds one GEM reference, like Linux's dma-buf file. */
static void dma_buf_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode)) gem_object_release((gem_object_t *)vnode->private);
}

static vnode_ops_t dma_buf_operations = { .release = dma_buf_release, .mmap_phys = dma_buf_mmap_physical };

/* A new reference to the object's dma-buf node; the first one takes the node's GEM reference. */
static vnode_t *dma_buf_reference(gem_object_t *object) {
    if (object->dma_buf.reference_count == 0) gem_object_reference(object);
    vnode_retain(&object->dma_buf);
    return &object->dma_buf;
}

/* Host blobs (with_guest_memory = 0) live in host memory; they get an address only when mapped into the host-visible region. */
gem_object_t *gem_object_allocate(uint64_t size, int with_guest_memory) {
    int slot = 0;
    while (slot < DRM_OBJECT_MAX && objects[slot]) slot++;
    if (slot == DRM_OBJECT_MAX) return NULL;
    uint64_t page_count = (size + DRM_PAGE_SIZE - 1) / DRM_PAGE_SIZE;
    gem_object_t *object = (gem_object_t *)kmalloc(sizeof(gem_object_t));
    if (!object) return NULL;
    drm_zero(object, sizeof(*object));
    if (with_guest_memory) {
        void *pages = pmm_alloc_contiguous(page_count);
        if (!pages) { kfree(object); return NULL; }
        drm_zero(phys_to_virt((uint64_t)pages), page_count * DRM_PAGE_SIZE);
        object->physical_address = (uint64_t)pages;
    }
    object->size = page_count * DRM_PAGE_SIZE;
    object->resource_id = virtio_gpu_resource_id_allocate();
    object->map_offset = (uint64_t)(slot + 1) << DRM_MAP_OFFSET_SHIFT;
    object->reference_count = 1;
    object->dma_buf.type = VFS_TYPE_CHR;
    object->dma_buf.ops = &dma_buf_operations;
    object->dma_buf.private = object;
    object->dma_buf.size = object->size;
    objects[slot] = object;
    return object;
}

gem_object_t *gem_object_at(int slot) { return slot >= 0 && slot < DRM_OBJECT_MAX ? objects[slot] : NULL; }

void gem_object_reference(gem_object_t *object) { object->reference_count++; }

/* Every mapping holds a reference through dma_buf (mmap_redirect), so nothing maps the object once it is freed. */
void gem_object_release(gem_object_t *object) {
    if (--object->reference_count) return;
    if (object->host_visible) virtio_gpu_resource_unmap_blob(object->resource_id);
    if (object->host_resource_created) virtio_gpu_resource_unref(object->resource_id);
    if (object->physical_address && !object->host_visible)
        pmm_free_contiguous((void *)object->physical_address, object->size / DRM_PAGE_SIZE);
    objects[(object->map_offset >> DRM_MAP_OFFSET_SHIFT) - 1] = NULL;
    kfree(object);
}

/* Finishes creation: attaches guest pages to the new host resource and hands the object to a handle. */
int64_t gem_object_publish(drm_client_t *client, gem_object_t *object, int host_resource_created, uint32_t *handle) {
    int64_t result = -EIO;
    object->host_resource_created = host_resource_created;
    /* Blobs receive their guest pages in RESOURCE_CREATE_BLOB itself. */
    if (host_resource_created && (object->blob_mem ||
        virtio_gpu_resource_attach_backing(object->resource_id, object->physical_address, (uint32_t)object->size)))
        result = drm_handle_create(client, object, handle);
    gem_object_release(object);
    return result;
}

gem_object_t *drm_handle_lookup(drm_client_t *client, uint32_t handle) {
    if (handle == 0 || handle > DRM_HANDLE_MAX) return NULL;
    return client->handles[handle - 1];
}

/* Like Linux virtio_gpu_gem_object_open: 3D objects join the client's context. */
int64_t drm_handle_create(drm_client_t *client, gem_object_t *object, uint32_t *handle) {
    for (uint32_t candidate = 1; candidate <= DRM_HANDLE_MAX; candidate++) {
        if (client->handles[candidate - 1] == object) { *handle = candidate; return 0; }
    }
    uint32_t slot = 0;
    while (slot < DRM_HANDLE_MAX && client->handles[slot]) slot++;
    if (slot == DRM_HANDLE_MAX) return -ENOSPC;
    if (virtio_gpu_has_virgl()) {
        int64_t result = drm_context_ensure(client);
        if (result) return result;
        if (!virtio_gpu_context_attach_resource(client->context_id, object->resource_id)) return -EIO;
    }
    gem_object_reference(object);
    client->handles[slot] = object;
    *handle = slot + 1;
    return 0;
}

int64_t drm_handle_close(drm_client_t *client, uint32_t handle) {
    gem_object_t *object = drm_handle_lookup(client, handle);
    if (!object) return -EINVAL;
    if (virtio_gpu_has_virgl() && client->context_created)
        virtio_gpu_context_detach_resource(client->context_id, object->resource_id);
    client->handles[handle - 1] = NULL;
    gem_object_release(object);
    return 0;
}

/* ── File descriptors for PRIME buffers and fences ──────────────────────── */


int64_t drm_file_descriptor_install(vnode_t *vnode, uint32_t flags) {
    fd_table_t *table = fd_table_current();
    if (!table) return -EBADF;
    open_file_t *file;
    int result = open_file_from_vnode(vnode, "/dmabuf:", flags & DRM_RDWR, &file);
    if (result < 0) return result;
    return fd_install(table, file, 0, (flags & DRM_CLOEXEC) != 0);
}

vnode_t *drm_file_descriptor_vnode(int32_t file_descriptor) {
    fd_table_t *table = fd_table_current();
    open_file_t *file = table ? fd_get(table, file_descriptor) : NULL;
    return file ? file->vnode : NULL;
}

static uint64_t gem_object_mmap_physical(gem_object_t *object, uint64_t offset, uint64_t *size) {
    if (offset >= object->size || !object->physical_address) return 0;
    *size = object->size - offset;
    return object->physical_address + offset;
}

static uint64_t dma_buf_mmap_physical(vnode_t *vnode, uint64_t offset, uint64_t *size) {
    return gem_object_mmap_physical((gem_object_t *)vnode->private, offset, size);
}

static int64_t drm_prime_handle_to_fd(drm_client_t *client, void *data) {
    struct drm_prime_handle *arguments = data;
    if (arguments->flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;
    gem_object_t *object = drm_handle_lookup(client, arguments->handle);
    if (!object) return -ENOENT;
    vnode_t *dma_buf = dma_buf_reference(object);
    int64_t file_descriptor = drm_file_descriptor_install(dma_buf, arguments->flags);
    vnode_release(dma_buf);
    if (file_descriptor < 0) return file_descriptor;
    arguments->fd = (int32_t)file_descriptor;
    return 0;
}

static int64_t drm_prime_fd_to_handle(drm_client_t *client, void *data) {
    struct drm_prime_handle *arguments = data;
    vnode_t *vnode = drm_file_descriptor_vnode(arguments->fd);
    if (!vnode) return -EBADF;
    if (vnode->ops != &dma_buf_operations) return -EINVAL;
    return drm_handle_create(client, (gem_object_t *)vnode->private, &arguments->handle);
}

/* ── Core ioctls ────────────────────────────────────────────────────────── */

/* Linux drm_copy_field: the length is always reported, the string copied only into a non-NULL buffer. */
static int version_field_copy(uint64_t *user_length, uint64_t user_buffer, const char *value) {
    uint64_t length = string_length(value);
    uint64_t copy_length = length < *user_length ? length : *user_length;
    *user_length = length;
    if (!copy_length || !user_buffer) return 0;
    return copy_to_user(user_buffer, value, copy_length);
}

static int64_t drm_version(drm_client_t *client, void *data) {
    (void)client;
    struct drm_version *version = data;
    version->version_major = DRM_DRIVER_MAJOR;
    version->version_minor = DRM_DRIVER_MINOR;
    version->version_patchlevel = DRM_DRIVER_PATCHLEVEL;
    int result = version_field_copy(&version->name_len, version->name, DRM_DRIVER_NAME);
    if (!result) result = version_field_copy(&version->date_len, version->date, DRM_DRIVER_DATE);
    if (!result) result = version_field_copy(&version->desc_len, version->desc, DRM_DRIVER_DESCRIPTION);
    return result;
}

static int64_t drm_gem_close(drm_client_t *client, void *data) {
    return drm_handle_close(client, ((struct drm_gem_close *)data)->handle);
}

static int64_t drm_get_cap(drm_client_t *client, void *data) {
    (void)client;
    struct drm_get_cap *request = data;
    switch (request->capability) {
    case DRM_CAP_DUMB_BUFFER:          request->value = 1; return 0;
    case DRM_CAP_VBLANK_HIGH_CRTC:     request->value = 1; return 0;
    case DRM_CAP_DUMB_PREFERRED_DEPTH: request->value = 0; return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:   request->value = 0; return 0;
    case DRM_CAP_PRIME:                request->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT; return 0;
    case DRM_CAP_TIMESTAMP_MONOTONIC:  request->value = 1; return 0;
    case DRM_CAP_ASYNC_PAGE_FLIP:      request->value = 0; return 0;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:        request->value = DRM_CURSOR_SIZE; return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:     request->value = 0; return 0;
    case DRM_CAP_PAGE_FLIP_TARGET:     request->value = 0; return 0;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT: request->value = 1; return 0;
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:     request->value = 0; return 0;
    default:                           return -EINVAL;
    }
}

/* No atomic or universal-plane support yet, so only the two passive client capabilities are accepted. */
static int64_t drm_set_client_cap(drm_client_t *client, void *data) {
    (void)client;
    struct drm_set_client_cap *request = data;
    if (request->value > 1) return -EINVAL;
    switch (request->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
    case DRM_CLIENT_CAP_ASPECT_RATIO:  return 0;
    case DRM_CLIENT_CAP_ATOMIC:        return -EOPNOTSUPP;
    default:                           return -EINVAL;
    }
}

/* Single-seat system: every client may be master. */
static int64_t drm_master_change(drm_client_t *client, void *data) {
    (void)client; (void)data;
    return 0;
}

static const drm_ioctl_descriptor_t ioctl_table[] = {
    { DRM_IOCTL_VERSION,              drm_version,                1 },
    { DRM_IOCTL_GEM_CLOSE,            drm_gem_close,              1 },
    { DRM_IOCTL_GET_CAP,              drm_get_cap,                1 },
    { DRM_IOCTL_SET_CLIENT_CAP,       drm_set_client_cap,         0 },
    { DRM_IOCTL_SET_MASTER,           drm_master_change,          0 },
    { DRM_IOCTL_DROP_MASTER,          drm_master_change,          0 },
    { DRM_IOCTL_PRIME_HANDLE_TO_FD,   drm_prime_handle_to_fd,     1 },
    { DRM_IOCTL_PRIME_FD_TO_HANDLE,   drm_prime_fd_to_handle,     1 },
    { DRM_IOCTL_MODE_GETRESOURCES,    drm_mode_getresources,      0 },
    { DRM_IOCTL_MODE_GETCRTC,         drm_mode_getcrtc,           0 },
    { DRM_IOCTL_MODE_SETCRTC,         drm_mode_setcrtc,           0 },
    { DRM_IOCTL_MODE_GETENCODER,      drm_mode_getencoder,        0 },
    { DRM_IOCTL_MODE_GETCONNECTOR,    drm_mode_getconnector,      0 },
    { DRM_IOCTL_MODE_ADDFB,           drm_mode_addfb,             0 },
    { DRM_IOCTL_MODE_RMFB,            drm_mode_rmfb,              0 },
    { DRM_IOCTL_MODE_PAGE_FLIP,       drm_mode_page_flip,         0 },
    { DRM_IOCTL_MODE_DIRTYFB,         drm_mode_dirtyfb,           0 },
    { DRM_IOCTL_MODE_CREATE_DUMB,     drm_mode_create_dumb,       0 },
    { DRM_IOCTL_MODE_MAP_DUMB,        drm_mode_map_dumb,          0 },
    { DRM_IOCTL_MODE_DESTROY_DUMB,    drm_mode_destroy_dumb,      0 },
    { DRM_IOCTL_MODE_ADDFB2,          drm_mode_addfb2,            0 },
    { DRM_IOCTL_VIRTGPU_MAP,                virtgpu_map,                1 },
    { DRM_IOCTL_VIRTGPU_EXECBUFFER,         virtgpu_execbuffer,         1 },
    { DRM_IOCTL_VIRTGPU_GETPARAM,           virtgpu_getparam,           1 },
    { DRM_IOCTL_VIRTGPU_RESOURCE_CREATE,    virtgpu_resource_create,    1 },
    { DRM_IOCTL_VIRTGPU_RESOURCE_INFO,      virtgpu_resource_info,      1 },
    { DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, virtgpu_transfer_from_host, 1 },
    { DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST,   virtgpu_transfer_to_host,   1 },
    { DRM_IOCTL_VIRTGPU_WAIT,               virtgpu_wait,               1 },
    { DRM_IOCTL_VIRTGPU_GET_CAPS,           virtgpu_get_caps,           1 },
    { DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, virtgpu_resource_create_blob, 1 },
    { DRM_IOCTL_VIRTGPU_CONTEXT_INIT,       virtgpu_context_init,       1 },
};

/* Matches by number like Linux drm_ioctl, so older and newer struct sizes both work. */
static const drm_ioctl_descriptor_t *ioctl_find(uint32_t number) {
    for (uint64_t index = 0; index < sizeof(ioctl_table) / sizeof(ioctl_table[0]); index++)
        if (DRM_IOCTL_NR(ioctl_table[index].request) == number) return &ioctl_table[index];
    return NULL;
}

/* ── vnode operations of /dev/dri/card0 and renderD128 ──────────────────── */

static int64_t drm_node_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    const drm_ioctl_descriptor_t *descriptor = ioctl_find(DRM_IOCTL_NR((uint32_t)request));
    if (!descriptor) return -EINVAL;
    if ((uintptr_t)vnode->private == DRM_NODE_RENDER && !descriptor->render_allowed) return -EACCES;
    drm_client_t *client = client_for_current_process();
    if (!client) return -ENOMEM;

    uint32_t user_size = DRM_IOCTL_SIZE((uint32_t)request);
    uint32_t direction = DRM_IOCTL_DIRECTION((uint32_t)request) & DRM_IOCTL_DIRECTION(descriptor->request);
    uint32_t input_size = (direction & DRM_IOCTL_DIRECTION_WRITE) ? user_size : 0;
    uint32_t output_size = (direction & DRM_IOCTL_DIRECTION_READ) ? user_size : 0;
    uint64_t buffer[DRM_IOCTL_BUFFER_SIZE / sizeof(uint64_t)];
    if (user_size > sizeof(buffer) || DRM_IOCTL_SIZE(descriptor->request) > sizeof(buffer)) return -EINVAL;

    drm_zero(buffer, sizeof(buffer));
    if (copy_from_user(buffer, argument, input_size) < 0) return -EFAULT;
    int64_t result = descriptor->handler(client, buffer);
    if (copy_to_user(argument, buffer, output_size) < 0) return -EFAULT;   /* Linux drm_ioctl copies out whatever the result */
    return result;
}

static int drm_node_open(vnode_t *vnode, struct open_file *file) {
    (void)vnode; (void)file;
    drm_client_t *client = client_for_current_process();
    if (!client) return -ENOMEM;
    client->open_count++;
    return 0;
}

/* Forked children share fds without an open() call, so they never release the parent's client. */
static void drm_node_close(vnode_t *vnode, struct open_file *file) {
    (void)vnode; (void)file;
    drm_client_t *client = client_find(current_process_id());
    if (!client || client->open_count == 0) return;
    if (--client->open_count == 0) client_release(client);
}

/* Returns queued page-flip events; never blocks (poll() first, as libdrm's drmHandleEvent users do). */
static int64_t drm_node_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    drm_client_t *client = client_find(current_process_id());
    if (!client || client->event_count == 0) return -EAGAIN;
    if (length < sizeof(struct drm_event_vblank)) return -EINVAL;
    uint64_t copied = 0;
    while (client->event_count && copied + sizeof(struct drm_event_vblank) <= length) {
        drm_copy((uint8_t *)buffer + copied, &client->events[client->event_head], sizeof(struct drm_event_vblank));
        client->event_head = (client->event_head + 1) % DRM_EVENT_QUEUE_SIZE;
        client->event_count--;
        copied += sizeof(struct drm_event_vblank);
    }
    return (int64_t)copied;
}

static int drm_node_poll(vnode_t *vnode, int events, poll_table_t *table) {
    (void)vnode;
    drm_client_t *client = client_find(current_process_id());
    if (client) poll_wait(table, &client->event_queue);
    int ready = events & POLLOUT;
    if ((events & POLLIN) && client && client->event_count) ready |= POLLIN;
    return ready;
}

/* The mapping then retains the object's dma_buf node, so like Linux's drm_gem_vm_open it holds the object until munmap. */
static vnode_t *drm_node_mmap_redirect(vnode_t *vnode, uint64_t *offset) {
    (void)vnode;
    uint64_t slot = (*offset >> DRM_MAP_OFFSET_SHIFT) - 1;
    if (*offset >> DRM_MAP_OFFSET_SHIFT == 0 || slot >= DRM_OBJECT_MAX || !objects[slot]) return NULL;
    *offset -= objects[slot]->map_offset;
    return dma_buf_reference(objects[slot]);
}

static vnode_ops_t drm_node_operations = {
    .open      = drm_node_open,
    .close     = drm_node_close,
    .read      = drm_node_read,
    .poll      = drm_node_poll,
    .mmap_redirect = drm_node_mmap_redirect,
    .ioctl     = drm_node_ioctl,
};

static void device_node_create(vnode_t *dri_directory, const char *name, uintptr_t node_type, uint32_t minor) {
    vnode_t *node = ramfs_create_node(dri_directory, name, VFS_TYPE_CHR, &drm_node_operations, (void *)node_type);
    if (node) node->represented_device = vfs_device_encode(DRM_MAJOR, minor);
}

/* Linux layout: PCI function -> virtio0 -> drm/{card0,renderD128}; libdrm's drmGetDevices2 walks it. */
static int sysfs_entries_create(void) {
    sysfs_device_t pci_function, virtio_device;
    return sysfs_pci_device_add(virtio_gpu_pci_device(), "virtio-pci", &pci_function) &&
           sysfs_child_device_add(&pci_function, "virtio0", "virtio", DRM_DRIVER_NAME, &virtio_device) &&
           sysfs_character_device_add(&virtio_device, "drm", "card0", "dri/card0", DRM_MAJOR, DRM_PRIMARY_MINOR) &&
           sysfs_character_device_add(&virtio_device, "drm", "renderD128", "dri/renderD128", DRM_MAJOR, DRM_RENDER_MINOR);
}

void drm_create_device_nodes(vnode_t *dri_directory) {
    drm_mode_initialize();
    device_node_create(dri_directory, "card0", DRM_NODE_PRIMARY, DRM_PRIMARY_MINOR);
    device_node_create(dri_directory, "renderD128", DRM_NODE_RENDER, DRM_RENDER_MINOR);
    if (!sysfs_entries_create()) serial_puts("[DRM] could not create the /sys entries\n");
    serial_puts("[DRM] /dev/dri/card0 and /dev/dri/renderD128 registered (virtio_gpu).\n");
}
