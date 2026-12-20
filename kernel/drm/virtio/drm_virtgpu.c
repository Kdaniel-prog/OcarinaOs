/* kernel/drm/virtio/drm_virtgpu.c — the virtio-gpu DRM driver: ioctls (Linux virtgpu_drm.h) used by Mesa's virgl and venus drivers, object callbacks, driver table. See docs/drivers/graphics.md */
#include "drm/drm_private.h"
#include "drivers/gpu/virtio/virtio_gpu.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "lib/data_structures/range_allocator.h"
#include "hal/platform/serial.h"

#define PIPE_TEXTURE_2D            2
#define VIRTGPU_MAX_RINGS          64
#define CONTEXT_PARAMETERS_MAX     4      /* distinct VIRTGPU_CONTEXT_PARAM_* values, as Linux checks */
#define CAPSET_ID_LIMIT            64
#define EXECBUFFER_SIZE_MAX        (1024ULL * 1024ULL)
#define COMMAND_ALIGNMENT          4
#define BLOB_FLAGS_SUPPORTED       (VIRTGPU_BLOB_FLAG_USE_MAPPABLE | VIRTGPU_BLOB_FLAG_USE_SHAREABLE)

/* virgl context ids, one per open file (Linux virtio_gpu_driver_open uses an ida). */
static id_table_t context_ids = ID_TABLE_INITIALIZER(1);
static spinlock_t context_id_lock = SPINLOCK_INITIALIZER;
static range_allocator_t host_visible_ranges;
static int host_visible_ranges_ready;
static spinlock_t host_visible_lock = SPINLOCK_INITIALIZER;   /* the two above, like Linux's drm_mm lock */

static vnode_ops_t signalled_fence_operations;
static vnode_t signalled_fence = { .type = VFS_TYPE_CHR, .ops = &signalled_fence_operations };

/* Submissions finish before their ioctl returns, so the out-fence handed to userspace is always signalled. */
static int signalled_fence_poll(vnode_t *vnode, int events, struct poll_table *table) {
    (void)vnode; (void)table;
    return events & POLLIN;
}

/* SYNC_IOC_MERGE of two signalled fences is another signalled fence (libsync's sync_merge, used by Mesa's virgl). */
static int64_t signalled_fence_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    (void)vnode;
    if (request != SYNC_IOC_MERGE) return -EINVAL;
    struct sync_merge_data merge;
    if (copy_from_user(&merge, argument, sizeof(merge)) < 0) return -EFAULT;
    if (merge.flags || merge.pad) return -EINVAL;
    vnode_t *other;
    if (drm_file_descriptor_vnode(merge.fd2, &signalled_fence_operations, &other)) return -ENOENT;
    vnode_release(other);
    int64_t file_descriptor = drm_file_descriptor_install(&signalled_fence, DRM_CLOEXEC);
    if (file_descriptor < 0) return file_descriptor;
    merge.fence = (int32_t)file_descriptor;
    return copy_to_user(argument, &merge, sizeof(merge));
}

static vnode_ops_t signalled_fence_operations = { .poll = signalled_fence_poll, .ioctl = signalled_fence_ioctl };

/* Copies size bytes from userspace into the staging runs, run by run. */
static int64_t staging_fill(const page_runs_t *staging, uint64_t user_commands, uint32_t size) {
    uint64_t offset = 0;
    for (uint32_t index = 0; index < staging->run_count && offset < size; index++) {
        const page_run_t *run = page_runs_entry(staging, index);
        uint64_t length = run->page_count * DRM_PAGE_SIZE < size - offset ? run->page_count * DRM_PAGE_SIZE : size - offset;
        if (copy_from_user(phys_to_virt(run->physical_address), user_commands + offset, length) < 0) return -EFAULT;
        offset += length;
    }
    return 0;
}

/* Stages the stream in scatter-gather runs (no large contiguous block): submissions sleep, so user memory could change. */
static int64_t commands_submit(drm_file_t *file, const virtio_gpu_submission_t *submission, uint64_t user_commands, uint64_t *fence_id) {
    if (submission->size > EXECBUFFER_SIZE_MAX) return -EINVAL;
    page_runs_t staging = { 0 };
    if (submission->size && !page_runs_allocate(&staging, (submission->size + DRM_PAGE_SIZE - 1) / DRM_PAGE_SIZE, MEMORY_TAG))
        return -ENOMEM;
    int64_t result = staging_fill(&staging, user_commands, submission->size);
    virtio_gpu_submission_t staged = *submission;
    staged.context_id = file->context_id;
    staged.commands = &staging;
    if (!result && !virtio_gpu_submit_3d(&staged, fence_id)) result = -EIO;
    page_runs_free(&staging);
    return result;
}

static uint64_t supported_capset_mask(void) {
    uint64_t mask = 0;
    virtio_gpu_capset_t capset;
    for (int index = 0; virtio_gpu_capset_info(index, &capset); index++)
        if (capset.id < CAPSET_ID_LIMIT) mask |= 1ULL << capset.id;
    return mask;
}

static int host_visible_available(void) {
    uint64_t base, size;
    return virtio_gpu_host_visible_region(&base, &size);
}

/* ── Contexts and object callbacks (Linux virtgpu_kms.c, virtgpu_gem.c) ── */

static int64_t virtgpu_file_open(drm_file_t *file) {
    uint64_t flags = spinlock_acquire_save(&context_id_lock);
    int allocated = id_table_allocate(&context_ids, file, &file->context_id);
    spinlock_release_restore(&context_id_lock, flags);
    return allocated ? 0 : -ENOMEM;
}

static int context_created(drm_file_t *file) { return __atomic_load_n(&file->context_created, __ATOMIC_ACQUIRE); }

/* Destroying the context drops every resource attached to it on the host. */
static void virtgpu_file_release(drm_file_t *file) {
    if (context_created(file)) virtio_gpu_context_destroy(file->context_id);
    uint64_t flags = spinlock_acquire_save(&context_id_lock);
    id_table_remove(&context_ids, file->context_id);
    spinlock_release_restore(&context_id_lock, flags);
}

/* Called with context_lock held. */
static int64_t context_create_locked(drm_file_t *file) {
    if (file->context_created) return 0;
    if (!virtio_gpu_context_create(file->context_id, file->context_capset_id, "ocarina")) return -ENOMEM;
    __atomic_store_n(&file->context_created, 1, __ATOMIC_RELEASE);
    serial_puts("[DRM] 3D context ");
    serial_put_decimal(file->context_id);
    serial_puts(" created\n");
    return 0;
}

/* Two threads may race to create the context; context_lock lets only one send the command (Linux virtio_gpu_create_context). */
static int64_t context_ensure(drm_file_t *file) {
    if (context_created(file)) return 0;
    sleep_lock_acquire(&file->context_lock);
    int64_t result = context_create_locked(file);
    sleep_lock_release(&file->context_lock);
    return result;
}

/* Like Linux virtio_gpu_gem_object_open: with virgl, an object joins the context of every file that holds a handle. */
static int64_t virtgpu_object_open(drm_file_t *file, gem_object_t *object) {
    if (!virtio_gpu_has_virgl()) return 0;
    int64_t result = context_ensure(file);
    if (result) return result;
    return virtio_gpu_context_attach_resource(file->context_id, object->resource_id) ? 0 : -EIO;
}

static void virtgpu_object_close(drm_file_t *file, gem_object_t *object) {
    if (virtio_gpu_has_virgl() && context_created(file))
        virtio_gpu_context_detach_resource(file->context_id, object->resource_id);
}

static void host_visible_range_free(uint64_t start, uint64_t size) {
    uint64_t flags = spinlock_acquire_save(&host_visible_lock);
    int freed = range_free(&host_visible_ranges, start, size);
    spinlock_release_restore(&host_visible_lock, flags);
    if (!freed) serial_puts("[DRM] host-visible range lost: out of memory\n");
}

/* The host-visible range is given back only after the host has unmapped it, so no other blob can land there early. */
static void virtgpu_object_free(gem_object_t *object) {
    if (object->host_visible) {
        virtio_gpu_resource_unmap_blob(object->resource_id);
        host_visible_range_free(object->host_visible_address, object->size);
    }
    if (object->host_resource_created) virtio_gpu_resource_unref(object->resource_id);
}

/* ── Driver ioctls (Linux virtgpu_ioctl.c) ──────────────────────────────── */

static int64_t virtgpu_getparam(drm_file_t *file, void *data) {
    (void)file;
    struct drm_virtgpu_getparam *parameter = data;
    int value;
    switch (parameter->param) {
    case VIRTGPU_PARAM_3D_FEATURES:          value = virtio_gpu_has_virgl(); break;
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:     value = 1; break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:        value = virtio_gpu_has_resource_blob(); break;
    case VIRTGPU_PARAM_HOST_VISIBLE:         value = host_visible_available(); break;
    case VIRTGPU_PARAM_CROSS_DEVICE:         value = 0; break;
    case VIRTGPU_PARAM_CONTEXT_INIT:         value = virtio_gpu_has_context_init(); break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs: value = (int)supported_capset_mask(); break;
    default:                                 return -EINVAL;
    }
    return put_user(value, parameter->value);
}

static int64_t virtgpu_get_caps(drm_file_t *file, void *data) {
    (void)file;
    struct drm_virtgpu_get_caps *request = data;
    if (virtio_gpu_capset_count() == 0) return -ENOSYS;
    if (request->size == 0) return -EINVAL;
    virtio_gpu_capset_t capset;
    int index = 0;
    while (virtio_gpu_capset_info(index, &capset) && (capset.id != request->cap_set_id || capset.max_version < request->cap_set_ver))
        index++;
    if (index == virtio_gpu_capset_count()) return -EINVAL;
    uint32_t size = request->size < capset.max_size ? request->size : capset.max_size;
    void *capabilities = kmalloc(size);
    if (!capabilities) return -ENOMEM;
    int64_t result = virtio_gpu_capset_read(capset.id, request->cap_set_ver, capabilities, size) ? 0 : -EIO;
    if (!result) result = copy_to_user(request->addr, capabilities, size);
    kfree(capabilities);
    return result;
}

static int64_t context_parameter_apply(drm_file_t *file, const struct drm_virtgpu_context_set_param *parameter) {
    uint64_t value = parameter->value;
    switch (parameter->param) {
    case VIRTGPU_CONTEXT_PARAM_CAPSET_ID:
        if (file->context_capset_id || value >= CAPSET_ID_LIMIT || !(supported_capset_mask() & (1ULL << value)))
            return -EINVAL;
        file->context_capset_id = (uint32_t)value;
        return 0;
    case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
        if (value > VIRTGPU_MAX_RINGS) return -EINVAL;
        file->ring_count = (uint32_t)value;
        return 0;
    case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:   /* fences complete synchronously, nothing to poll */
    case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME:
        return 0;
    default:
        return -EINVAL;
    }
}

/* Same checks and locking as Linux virtio_gpu_context_init_ioctl. */
static int64_t virtgpu_context_init(drm_file_t *file, void *data) {
    struct drm_virtgpu_context_init *init = data;
    if (!virtio_gpu_has_context_init() || !virtio_gpu_has_virgl()) return -EINVAL;
    if (init->num_params > CONTEXT_PARAMETERS_MAX) return -EINVAL;
    struct drm_virtgpu_context_set_param parameters[CONTEXT_PARAMETERS_MAX];
    if (copy_from_user(parameters, init->ctx_set_params, (uint64_t)init->num_params * sizeof(parameters[0])) < 0)
        return -EFAULT;
    sleep_lock_acquire(&file->context_lock);
    int64_t result = file->context_created || file->context_initialized ? -EEXIST : 0;
    for (uint32_t index = 0; !result && index < init->num_params; index++)
        result = context_parameter_apply(file, &parameters[index]);
    if (!result) {
        file->context_initialized = 1;
        result = context_create_locked(file);
    }
    sleep_lock_release(&file->context_lock);
    return result;
}

static int64_t virtgpu_resource_create(drm_file_t *file, void *data) {
    struct drm_virtgpu_resource_create *create = data;
    int virgl = virtio_gpu_has_virgl();
    if (!virgl && (create->depth > 1 || create->nr_samples > 1 || create->last_level > 1 ||
                   create->target != PIPE_TEXTURE_2D || create->array_size > 1)) return -EINVAL;
    int64_t result = virgl ? context_ensure(file) : 0;
    if (result) return result;
    gem_object_t *object;
    result = gem_object_create(file, create->size ? create->size : DRM_PAGE_SIZE, 1, &object);
    if (result) return result;
    object->is_3d = virgl;
    object->pitch = virgl ? 0 : create->width * DRM_BYTES_PER_PIXEL;
    uint32_t resource_id = object->resource_id;
    if (virgl) {
        virtio_gpu_resource_3d_t parameters = {
            create->target, create->format, create->bind, create->width, create->height,
            create->depth, create->array_size, create->last_level, create->nr_samples, create->flags,
        };
        object->host_resource_created = virtio_gpu_resource_create_3d(resource_id, &parameters);
    } else {
        object->host_resource_created = virtio_gpu_resource_create_2d(resource_id, create->format, create->width, create->height);
    }
    result = gem_object_publish(file, object, &create->bo_handle);
    if (result) return result;
    create->res_handle = resource_id;
    create->stride = 0;
    return 0;
}

static int64_t virtgpu_resource_info(drm_file_t *file, void *data) {
    struct drm_virtgpu_resource_info *info = data;
    gem_object_t *object = gem_object_lookup(file, info->bo_handle);
    if (!object) return -ENOENT;
    info->res_handle = object->resource_id;
    info->size = (uint32_t)object->size;
    info->blob_mem = object->blob_mem;
    gem_object_release(object);
    return 0;
}

static int64_t virtgpu_map(drm_file_t *file, void *data) {
    struct drm_virtgpu_map *map = data;
    gem_object_t *object = gem_object_lookup(file, map->handle);
    if (!object) return -ENOENT;
    map->offset = gem_object_map_offset(object);
    gem_object_release(object);
    return 0;
}

/* Both transfer ioctls share one layout (drm_virtgpu_3d_transfer_to_host == _from_host); the lookup reference spans the sleep. */
static int64_t transfer_3d(drm_file_t *file, const struct drm_virtgpu_3d_transfer_to_host *request, int to_host) {
    int64_t result = context_ensure(file);
    if (result) return result;
    gem_object_t *object = gem_object_lookup(file, request->bo_handle);
    if (!object) return -ENOENT;
    virtio_gpu_transfer_3d_t transfer = {
        .context_id = file->context_id,
        .resource_id = object->resource_id,
        .box = { request->box.x, request->box.y, request->box.z, request->box.w, request->box.h, request->box.d },
        .offset = request->offset,
        .level = request->level,
        .stride = request->stride,
        .layer_stride = request->layer_stride,
    };
    int done = to_host ? virtio_gpu_transfer_to_host_3d(&transfer, &object->last_fence_id)
                       : virtio_gpu_transfer_from_host_3d(&transfer, &object->last_fence_id);
    gem_object_release(object);
    return done ? 0 : -EIO;
}

static int64_t virtgpu_transfer_to_host(drm_file_t *file, void *data) {
    struct drm_virtgpu_3d_transfer_to_host *request = data;
    if (virtio_gpu_has_virgl()) return transfer_3d(file, request, 1);
    gem_object_t *object = gem_object_lookup(file, request->bo_handle);
    if (!object) return -ENOENT;
    virtio_gpu_rectangle_t rectangle = { request->box.x, request->box.y, request->box.w, request->box.h };
    int done = virtio_gpu_transfer_to_host_2d(object->resource_id, &rectangle, request->offset);
    gem_object_release(object);
    return done ? 0 : -EIO;
}

static int64_t virtgpu_transfer_from_host(drm_file_t *file, void *data) {
    if (!virtio_gpu_has_virgl()) return -ENOSYS;
    return transfer_3d(file, (const struct drm_virtgpu_3d_transfer_to_host *)data, 0);
}

/* A buffer is busy while the command carrying its last fence is still in flight on another thread. */
static int64_t virtgpu_wait(drm_file_t *file, void *data) {
    struct drm_virtgpu_3d_wait *wait = data;
    gem_object_t *object = gem_object_lookup(file, wait->handle);
    if (!object) return -ENOENT;
    int64_t result = virtio_gpu_fence_signalled(__atomic_load_n(&object->last_fence_id, __ATOMIC_ACQUIRE)) ? 0 : -EBUSY;
    gem_object_release(object);
    return result;
}

/* Copies the handles once, since they are used again after the submission sleeps; each look up is O(1). */
static int64_t execbuffer_handles_copy(drm_file_t *file, const struct drm_virtgpu_execbuffer *execbuffer, uint32_t **handles) {
    if (!execbuffer->num_bo_handles) return 0;
    if (execbuffer->num_bo_handles > DRM_FILE_OBJECT_MAX) return -EINVAL;
    uint64_t length = (uint64_t)execbuffer->num_bo_handles * sizeof(uint32_t);
    *handles = kmalloc(length);
    if (!*handles) return -ENOMEM;
    if (copy_from_user(*handles, execbuffer->bo_handles, length) < 0) return -EFAULT;
    for (uint32_t index = 0; index < execbuffer->num_bo_handles; index++)
        if (!drm_handle_exists(file, (*handles)[index])) return -ENOENT;
    return 0;
}

/* The objects are looked up again after the submission sleeps: a handle closed meanwhile is skipped. */
static void execbuffer_objects_fence(drm_file_t *file, const uint32_t *handles, uint32_t handle_count, uint64_t fence_id) {
    for (uint32_t index = 0; index < handle_count; index++) {
        gem_object_t *object = gem_object_lookup(file, handles[index]);
        if (!object) continue;
        __atomic_store_n(&object->last_fence_id, fence_id, __ATOMIC_RELEASE);
        gem_object_release(object);
    }
}

static int64_t execbuffer_flags_check(drm_file_t *file, const struct drm_virtgpu_execbuffer *execbuffer) {
    if ((execbuffer->flags & ~(uint32_t)VIRTGPU_EXECBUF_FLAGS) || execbuffer->num_in_syncobjs || execbuffer->num_out_syncobjs)
        return -EINVAL;
    if ((execbuffer->flags & VIRTGPU_EXECBUF_RING_IDX) && execbuffer->ring_idx >= file->ring_count) return -EINVAL;
    vnode_t *fence;
    if (execbuffer->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        if (drm_file_descriptor_vnode(execbuffer->fence_fd, &signalled_fence_operations, &fence)) return -EINVAL;
        vnode_release(fence);
    }
    return 0;
}

static int64_t virtgpu_execbuffer(drm_file_t *file, void *data) {
    struct drm_virtgpu_execbuffer *execbuffer = data;
    if (!virtio_gpu_has_virgl()) return -ENOSYS;
    uint32_t *handles = NULL;
    int64_t result = execbuffer_flags_check(file, execbuffer);
    if (!result) result = execbuffer_handles_copy(file, execbuffer, &handles);
    if (!result) result = context_ensure(file);
    virtio_gpu_submission_t submission = {
        .ring_index = (execbuffer->flags & VIRTGPU_EXECBUF_RING_IDX) ? (int)execbuffer->ring_idx : -1,
        .size = execbuffer->size,
    };
    uint64_t fence_id = 0;
    if (!result) result = commands_submit(file, &submission, execbuffer->command, &fence_id);
    if (!result) execbuffer_objects_fence(file, handles, execbuffer->num_bo_handles, fence_id);
    kfree(handles);
    if (result) return result;
    if (execbuffer->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
        int64_t file_descriptor = drm_file_descriptor_install(&signalled_fence, DRM_CLOEXEC);
        if (file_descriptor < 0) return file_descriptor;
        execbuffer->fence_fd = (int32_t)file_descriptor;
    }
    return 0;
}

/* Like Linux virtio_gpu_vram_map: a place in the host-visible region from a range allocator (drm_mm), then RESOURCE_MAP_BLOB. */
static int host_visible_range_allocate(uint64_t region_base, uint64_t region_size, uint64_t size, uint64_t *start) {
    uint64_t flags = spinlock_acquire_save(&host_visible_lock);
    if (!host_visible_ranges_ready)
        host_visible_ranges_ready = range_allocator_initialize(&host_visible_ranges, region_base, region_size);
    int allocated = host_visible_ranges_ready && range_allocate(&host_visible_ranges, size, start);
    spinlock_release_restore(&host_visible_lock, flags);
    return allocated;
}

static int host_visible_map(gem_object_t *object) {
    uint64_t region_base, region_size, start;
    if (!virtio_gpu_host_visible_region(&region_base, &region_size) ||
        !host_visible_range_allocate(region_base, region_size, object->size, &start)) return 0;
    if (!virtio_gpu_resource_map_blob(object->resource_id, start - region_base)) {
        host_visible_range_free(start, object->size);
        return 0;
    }
    object->host_visible_address = start;
    object->host_visible = 1;
    return 1;
}

/* Same checks as Linux's verify_blob (drivers/gpu/drm/virtio/virtgpu_ioctl.c). */
static int64_t blob_verify(const struct drm_virtgpu_resource_create_blob *create, int *guest_memory, int *host3d) {
    if (!virtio_gpu_has_resource_blob()) return -EINVAL;
    if (create->blob_flags & ~(uint32_t)BLOB_FLAGS_SUPPORTED) return -EINVAL;
    switch (create->blob_mem) {
    case VIRTGPU_BLOB_MEM_GUEST:        *guest_memory = 1; *host3d = 0; break;
    case VIRTGPU_BLOB_MEM_HOST3D_GUEST: *guest_memory = 1; *host3d = 1; break;
    case VIRTGPU_BLOB_MEM_HOST3D:       *guest_memory = 0; *host3d = 1; break;
    default:                            return -EINVAL;
    }
    if (*host3d) {
        if (!virtio_gpu_has_virgl() || create->cmd_size % COMMAND_ALIGNMENT) return -EINVAL;
    } else if (create->blob_id || create->cmd_size) {
        return -EINVAL;
    }
    if (!create->size) return -EINVAL;
    return 0;
}

/* The blob is created on the host and mapped before it gets a handle, so no other thread can close it half-built. */
static void blob_host_create(drm_file_t *file, gem_object_t *object, const struct drm_virtgpu_resource_create_blob *create) {
    int host3d = create->blob_mem != VIRTGPU_BLOB_MEM_GUEST;
    object->blob_mem = create->blob_mem;
    object->blob_flags = create->blob_flags;
    object->is_3d = host3d;
    virtio_gpu_blob_t blob = {
        .context_id = host3d ? file->context_id : 0,
        .blob_mem = create->blob_mem,
        .blob_flags = create->blob_flags,
        .blob_id = create->blob_id,
        .size = create->size,
        .guest_memory = object->guest_memory,
    };
    object->host_resource_created = virtio_gpu_resource_create_blob(object->resource_id, &blob);
}

static int64_t virtgpu_resource_create_blob(drm_file_t *file, void *data) {
    struct drm_virtgpu_resource_create_blob *create = data;
    int guest_memory, host3d;
    int64_t result = blob_verify(create, &guest_memory, &host3d);
    if (result) return result;
    if (virtio_gpu_has_virgl() && (result = context_ensure(file))) return result;
    virtio_gpu_submission_t submission = { .ring_index = -1, .size = create->cmd_size };
    if (create->cmd_size && (result = commands_submit(file, &submission, create->cmd, NULL))) return result;
    gem_object_t *object;
    if ((result = gem_object_create(file, create->size, guest_memory, &object))) return result;
    uint32_t resource_id = object->resource_id;
    blob_host_create(file, object, create);
    if (object->host_resource_created && !guest_memory && (create->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE) &&
        !host_visible_map(object)) {
        gem_object_release(object);
        return -ENOMEM;
    }
    result = gem_object_publish(file, object, &create->bo_handle);
    if (result) return result;
    create->res_handle = resource_id;
    return 0;
}

/* ── Driver table (Linux virtgpu_drv.c) ─────────────────────────────────── */

#define VIRTGPU_SCANOUT_ID 0

static int virtgpu_probe(void) {
    if (!virtio_gpu_active()) return 0;
    virtio_gpu_display_change_handler_set(drm_mode_outputs_changed);
    return 1;
}

static void virtgpu_display(drm_display_t *display) {
    virtio_gpu_display_t preferred;
    virtio_gpu_display(&preferred);
    *display = (drm_display_t){ preferred.width, preferred.height, preferred.width_millimeters, preferred.height_millimeters };
}

static int virtgpu_dumb_create(gem_object_t *object, uint32_t width, uint32_t height) {
    return virtio_gpu_resource_create_2d(object->resource_id, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, width, height);
}

/* Blobs receive their guest pages in RESOURCE_CREATE_BLOB itself. */
static int virtgpu_object_backing_attach(gem_object_t *object) {
    return object->blob_mem || virtio_gpu_resource_attach_backing(object->resource_id, &object->guest_memory);
}

static uint32_t virtgpu_outputs(drm_display_t *displays, int refresh) {
    virtio_gpu_display_t info[16];
    uint32_t count = virtio_gpu_outputs(info, refresh);
    for (unsigned i = 0; i < count; i++)
        displays[i] = (drm_display_t){ info[i].width, info[i].height, info[i].width_millimeters, info[i].height_millimeters };
    return count;
}

static int virtgpu_cursor(uint32_t output, gem_object_t *image, const struct drm_mode_cursor2 *request) {
    int move = !(request->flags & DRM_MODE_CURSOR_BO);
    uint32_t resource = 0;
    if (image && !move) {
        resource = virtio_gpu_resource_id_allocate();
        virtio_gpu_rectangle_t area = { 0, 0, DRM_CURSOR_SIZE, DRM_CURSOR_SIZE };
        if (!virtio_gpu_resource_create_2d(resource, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, DRM_CURSOR_SIZE, DRM_CURSOR_SIZE)) return 0;
        if (!virtio_gpu_resource_attach_backing(resource, &image->guest_memory) ||
            !virtio_gpu_transfer_to_host_2d(resource, &area, 0)) {
            virtio_gpu_resource_unref(resource);
            return 0;
        }
    }
    virtio_gpu_cursor_t cursor = {
        output, resource, (uint32_t)request->x, (uint32_t)request->y, (uint32_t)request->hot_x, (uint32_t)request->hot_y, move
    };
    int success = virtio_gpu_cursor(&cursor);
    if (resource) virtio_gpu_resource_unref(resource);
    return success;
}

static int virtgpu_output_set(uint32_t output, uint32_t resource, const drm_rectangle_t *rectangle) {
    virtio_gpu_rectangle_t visible = { rectangle->x, rectangle->y, rectangle->width, rectangle->height };
    return virtio_gpu_set_scanout(output, resource, &visible);
}

static int virtgpu_scanout_set(uint32_t resource_id, const drm_rectangle_t *rectangle) {
    virtio_gpu_rectangle_t visible = { rectangle->x, rectangle->y, rectangle->width, rectangle->height };
    return virtio_gpu_set_scanout(VIRTGPU_SCANOUT_ID, resource_id, &visible);
}

static int virtgpu_framebuffer_flush(const drm_framebuffer_t *framebuffer, const drm_rectangle_t *rectangle) {
    virtio_gpu_rectangle_t damage = { rectangle->x, rectangle->y, rectangle->width, rectangle->height };
    uint64_t offset = (uint64_t)rectangle->y * framebuffer->pitch + (uint64_t)rectangle->x * DRM_BYTES_PER_PIXEL;
    if (!framebuffer->host_owns_contents && !virtio_gpu_transfer_to_host_2d(framebuffer->resource_id, &damage, offset)) return 0;
    return virtio_gpu_resource_flush(framebuffer->resource_id, &damage);
}

#define VIRTGPU_IOCTL(request, handler) [DRM_IOCTL_NR(request) - DRM_COMMAND_BASE] = { request, handler, DRM_IOCTL_RENDER_ALLOW }

static const drm_ioctl_descriptor_t virtgpu_ioctls[] = {
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_MAP,                  virtgpu_map),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_EXECBUFFER,           virtgpu_execbuffer),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_GETPARAM,             virtgpu_getparam),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_RESOURCE_CREATE,      virtgpu_resource_create),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_RESOURCE_INFO,        virtgpu_resource_info),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST,   virtgpu_transfer_from_host),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST,     virtgpu_transfer_to_host),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_WAIT,                 virtgpu_wait),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_GET_CAPS,             virtgpu_get_caps),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, virtgpu_resource_create_blob),
    VIRTGPU_IOCTL(DRM_IOCTL_VIRTGPU_CONTEXT_INIT,         virtgpu_context_init),
};

const drm_driver_t virtgpu_driver = {
    .name = "virtio_gpu", .date = "0", .description = "virtio GPU",
    .version_major = 0, .version_minor = 1, .version_patchlevel = 0,
    .ioctls = virtgpu_ioctls,
    .ioctl_count = sizeof(virtgpu_ioctls) / sizeof(virtgpu_ioctls[0]),
    .firmware_resource_id = VIRTIO_GPU_FIRMWARE_RESOURCE_ID,
    .probe = virtgpu_probe,
    .device = virtio_gpu_device,
    .display = virtgpu_display,
    .file_open = virtgpu_file_open,
    .file_release = virtgpu_file_release,
    .resource_id_allocate = virtio_gpu_resource_id_allocate,
    .dumb_create = virtgpu_dumb_create,
    .object_backing_attach = virtgpu_object_backing_attach,
    .object_open = virtgpu_object_open,
    .object_close = virtgpu_object_close,
    .object_free = virtgpu_object_free,
    .cursor = virtgpu_cursor,
    .outputs = virtgpu_outputs,
    .output_set = virtgpu_output_set,
    .scanout_set = virtgpu_scanout_set,
    .framebuffer_flush = virtgpu_framebuffer_flush,
};
