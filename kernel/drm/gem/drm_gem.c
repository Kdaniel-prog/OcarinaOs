/* kernel/drm/gem/drm_gem.c — GEM buffer objects, per-file handles, mmap offsets and PRIME (Linux drm_gem.c, drm_prime.c). See docs/drivers/graphics.md */
#include "drm/drm_private.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"


/* Every object by id, for mmap offsets; an object leaves it in the same step its last reference goes. */
static id_table_t objects = ID_TABLE_INITIALIZER(1);

static uint64_t dma_buf_page(vnode_t *vnode, uint64_t page_index);

/* While anything references the dma-buf node (open files, mappings) it holds one GEM reference, like Linux's dma-buf file. */
static void dma_buf_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode)) gem_object_release((gem_object_t *)vnode->private);
}

static vnode_ops_t dma_buf_operations = { .release = dma_buf_release, .page = dma_buf_page };

/* A new reference to the object's dma-buf node; the first one takes the node's GEM reference. */
static vnode_t *dma_buf_reference(gem_object_t *object) {
    if (object->dma_buf.reference_count == 0) gem_object_reference(object);
    vnode_retain(&object->dma_buf);
    return &object->dma_buf;
}

/* Page behind page_index with a reference for the mapping, which drops it at unmap; host-visible memory is not PMM-managed. */
static uint64_t dma_buf_page(vnode_t *vnode, uint64_t page_index) {
    gem_object_t *object = (gem_object_t *)vnode->private;
    if (page_index >= object->size / DRM_PAGE_SIZE) return 0;
    if (object->host_visible) return object->host_visible_address + page_index * DRM_PAGE_SIZE;
    const page_run_t *run = page_runs_find(&object->guest_memory, page_index);
    uint64_t physical = run ? run->physical_address + (page_index - run->first_page) * DRM_PAGE_SIZE : 0;
    return physical && pmm_page_reference(physical) ? physical : 0;
}

/* ── Objects ────────────────────────────────────────────────────────────── */

static uint64_t file_memory_limit(void) { return pmm_total_pages() * DRM_PAGE_SIZE / 2; }

static int has_guest_memory(const gem_object_t *object) { return object->guest_memory.run_count != 0; }

static int guest_memory_allocate(page_runs_t *memory, uint64_t page_count) {
    if (!page_runs_allocate(memory, page_count, MEMORY_TAG)) return 0;
    for (uint32_t index = 0; index < memory->run_count; index++) {
        const page_run_t *run = page_runs_entry(memory, index);
        drm_zero(phys_to_virt(run->physical_address), run->page_count * DRM_PAGE_SIZE);
    }
    return 1;
}

static void owner_uncharge(gem_object_t *object) {
    drm_file_t *owner = object->owner;
    owner->object_count--;
    if (has_guest_memory(object)) owner->memory_bytes -= object->size;
    drm_file_put(owner);
}

static gem_object_t *object_allocate(uint64_t size) {
    gem_object_t *object = (gem_object_t *)kmalloc(sizeof(gem_object_t));
    if (!object) return NULL;
    drm_zero(object, sizeof(*object));
    if (!id_table_allocate(&objects, object, &object->id)) { kfree(object); return NULL; }
    object->size = size;
    object->reference_count = 1;
    object->dma_buf.type = VFS_TYPE_CHR;
    object->dma_buf.ops = &dma_buf_operations;
    object->dma_buf.private = object;
    object->dma_buf.size = size;
    return object;
}

/* Host blobs (with_guest_memory = 0) live in host memory; they get an address only when mapped into the host-visible region. */
int64_t gem_object_create(drm_file_t *owner, uint64_t size, int with_guest_memory, gem_object_t **created) {
    if (size == 0 || size > DRM_OBJECT_SIZE_MAX) return -EINVAL;
    uint64_t page_count = (size + DRM_PAGE_SIZE - 1) / DRM_PAGE_SIZE;
    uint64_t guest_bytes = with_guest_memory ? page_count * DRM_PAGE_SIZE : 0;
    if (owner->object_count >= DRM_FILE_OBJECT_MAX) return -ENOSPC;
    if (owner->memory_bytes + guest_bytes > file_memory_limit()) return -ENOMEM;
    gem_object_t *object = object_allocate(page_count * DRM_PAGE_SIZE);
    if (!object) return -ENOMEM;
    if (with_guest_memory && !guest_memory_allocate(&object->guest_memory, page_count)) {
        id_table_remove(&objects, object->id);
        kfree(object);
        return -ENOMEM;
    }
    object->owner = owner;
    owner->object_count++;
    owner->memory_bytes += guest_bytes;
    owner->reference_count++;
    object->resource_id = drm_device.driver->resource_id_allocate ? drm_device.driver->resource_id_allocate() : object->id;
    *created = object;
    return 0;
}

void gem_object_reference(gem_object_t *object) { object->reference_count++; }

/* Leaves the id table before anything sleeps, so no mmap can find an object that is being freed. */
void gem_object_release(gem_object_t *object) {
    if (--object->reference_count) return;
    id_table_remove(&objects, object->id);
    if (drm_device.driver->object_free) drm_device.driver->object_free(object);
    owner_uncharge(object);
    page_runs_free(&object->guest_memory);
    kfree(object);
}

uint64_t gem_object_map_offset(const gem_object_t *object) { return (uint64_t)object->id << DRM_MAP_OFFSET_SHIFT; }

/* Finishes creation: attaches guest pages to the new host resource, hands the object to a handle, drops the creation reference. */
int64_t gem_object_publish(drm_file_t *file, gem_object_t *object, uint32_t *handle) {
    int64_t result = -EIO;
    if (drm_device.driver->display_only || (object->host_resource_created && drm_device.driver->object_backing_attach(object)))
        result = drm_handle_create(file, object, handle);
    gem_object_release(object);
    return result;
}

/* ── Handles ────────────────────────────────────────────────────────────── */

static gem_handle_link_t *handle_link_find(const gem_object_t *object, const drm_file_t *file) {
    for (gem_handle_link_t *link = object->handles; link; link = link->next)
        if (link->file == file) return link;
    return NULL;
}

static void handle_link_remove(gem_object_t *object, const drm_file_t *file, uint32_t handle) {
    for (gem_handle_link_t **link = &object->handles; *link; link = &(*link)->next) {
        if ((*link)->file != file || (*link)->handle != handle) continue;
        gem_handle_link_t *removed = *link;
        *link = removed->next;
        kfree(removed);
        return;
    }
}

/* Takes a reference for the caller, like Linux drm_gem_object_lookup. */
gem_object_t *gem_object_lookup(drm_file_t *file, uint32_t handle) {
    gem_object_t *object = id_table_find(&file->handles, handle);
    if (object) gem_object_reference(object);
    return object;
}

int drm_handle_exists(drm_file_t *file, uint32_t handle) { return id_table_find(&file->handles, handle) != NULL; }

/* Like Linux drm_gem_handle_create_tail: the handle is reserved empty while the driver's open callback sleeps. */
int64_t drm_handle_create(drm_file_t *file, gem_object_t *object, uint32_t *handle) {
    gem_handle_link_t *existing = handle_link_find(object, file);
    if (existing) { *handle = existing->handle; return 0; }
    return drm_handle_duplicate(file, object, handle);
}

/* GETFB returns a fresh handle even when this file already owns the object. */
int64_t drm_handle_duplicate(drm_file_t *file, gem_object_t *object, uint32_t *handle) {
    if (file->handles.count >= DRM_FILE_OBJECT_MAX) return -ENOSPC;
    gem_handle_link_t *link = kmalloc(sizeof(gem_handle_link_t));
    if (!link || !id_table_allocate(&file->handles, NULL, &link->handle)) { kfree(link); return -ENOMEM; }
    gem_object_reference(object);
    int64_t result = !handle_link_find(object, file) && drm_device.driver->object_open ? drm_device.driver->object_open(file, object) : 0;
    if (result) {
        id_table_remove(&file->handles, link->handle);
        kfree(link);
        gem_object_release(object);
        return result;
    }
    link->file = file;
    link->next = object->handles;
    object->handles = link;
    id_table_replace(&file->handles, link->handle, object);
    *handle = link->handle;
    return 0;
}

/* The handle leaves the table before the detach command sleeps, so a second close finds nothing (Linux drm_gem_handle_delete). */
int64_t drm_handle_close(drm_file_t *file, uint32_t handle) {
    gem_object_t *object = id_table_remove(&file->handles, handle);
    if (!object) return -EINVAL;
    handle_link_remove(object, file, handle);
    if (!handle_link_find(object, file) && drm_device.driver->object_close) drm_device.driver->object_close(file, object);
    gem_object_release(object);
    return 0;
}

/* Last close of the file: the context is destroyed next, which drops its resources on the host, so no detach commands. */
void drm_handles_release(drm_file_t *file) {
    uint32_t handle = 1;
    gem_object_t *object;
    while ((object = id_table_next(&file->handles, &handle))) {
        id_table_remove(&file->handles, handle);
        handle_link_remove(object, file, handle);
        gem_object_release(object);
    }
}

int64_t drm_gem_close(drm_file_t *file, void *data) {
    return drm_handle_close(file, ((struct drm_gem_close *)data)->handle);
}

/* Like Linux drm_gem_mmap: an unknown offset is EINVAL, an object the file holds no handle to is EACCES. */
vnode_t *drm_gem_mmap_redirect(drm_file_t *file, uint64_t *offset, int *error) {
    uint64_t id = *offset >> DRM_MAP_OFFSET_SHIFT;
    gem_object_t *object = id <= UINT32_MAX ? id_table_find(&objects, (uint32_t)id) : NULL;
    if (!object) { *error = -EINVAL; return NULL; }
    if (!handle_link_find(object, file)) { *error = -EACCES; return NULL; }
    *offset -= gem_object_map_offset(object);
    return dma_buf_reference(object);
}

/* ── PRIME: dma-buf file descriptors ────────────────────────────────────── */

int64_t drm_prime_handle_to_fd(drm_file_t *file, void *data) {
    struct drm_prime_handle *arguments = data;
    if (arguments->flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;
    gem_object_t *object = gem_object_lookup(file, arguments->handle);
    if (!object) return -ENOENT;
    vnode_t *dma_buf = dma_buf_reference(object);
    int64_t file_descriptor = drm_file_descriptor_install(dma_buf, arguments->flags);
    vnode_release(dma_buf);
    gem_object_release(object);
    if (file_descriptor < 0) return file_descriptor;
    arguments->fd = (int32_t)file_descriptor;
    return 0;
}

/* Importing a buffer the file already holds returns the same handle, like Linux drm_prime_lookup_buf_handle. */
int64_t drm_prime_fd_to_handle(drm_file_t *file, void *data) {
    struct drm_prime_handle *arguments = data;
    vnode_t *vnode = drm_file_descriptor_vnode(arguments->fd);
    if (!vnode) return -EBADF;
    if (vnode->ops != &dma_buf_operations) { vnode_release(vnode); return -EINVAL; }
    gem_object_t *object = (gem_object_t *)vnode->private;
    gem_object_reference(object);
    vnode_release(vnode);   /* the fd may be closed while the context attach sleeps */
    int64_t result = drm_handle_create(file, object, &arguments->handle);
    gem_object_release(object);
    return result;
}
