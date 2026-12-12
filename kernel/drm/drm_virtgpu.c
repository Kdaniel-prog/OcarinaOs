/* kernel/drm/drm_virtgpu.c — virtio-gpu driver ioctls (Linux virtgpu_drm.h) used by Mesa's virgl and venus drivers. See docs/drivers/graphics.md */
#include "drm_private.h"
#include "display/virtio_gpu.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PIPE_TEXTURE_2D            2
#define VIRTGPU_MAX_RINGS          64
#define CAPSET_ID_LIMIT            64
#define EXECBUFFER_SIZE_MAX        (1024ULL * 1024ULL)

/* Submissions finish before their ioctl returns, so the out-fence handed to userspace is always signalled. */
static int signalled_fence_poll(vnode_t *vnode, int events) {
    (void)vnode;
    return events & POLLIN;
}

static vnode_ops_t signalled_fence_operations = { .poll = signalled_fence_poll };
static vnode_t signalled_fence = { .type = VFS_TYPE_CHR, .ops = &signalled_fence_operations };

/* Contiguous staging pages for command streams; grows to the largest submission seen. */
static uint64_t staging_physical;
static uint64_t staging_page_count;

static int staging_reserve(uint64_t size) {
    uint64_t page_count = (size + DRM_PAGE_SIZE - 1) / DRM_PAGE_SIZE;
    if (page_count <= staging_page_count) return 1;
    void *pages = pmm_alloc_contiguous(page_count);
    if (!pages) return 0;
    if (staging_page_count) pmm_free_contiguous((void *)staging_physical, staging_page_count);
    staging_physical = (uint64_t)pages;
    staging_page_count = page_count;
    return 1;
}

static uint64_t supported_capset_mask(void) {
    uint64_t mask = 0;
    virtio_gpu_capset_t capset;
    for (int index = 0; virtio_gpu_capset_info(index, &capset); index++)
        if (capset.id < CAPSET_ID_LIMIT) mask |= 1ULL << capset.id;
    return mask;
}

int64_t virtgpu_getparam(drm_client_t *client, void *data) {
    (void)client;
    struct drm_virtgpu_getparam *parameter = data;
    int value;
    switch (parameter->param) {
    case VIRTGPU_PARAM_3D_FEATURES:          value = virtio_gpu_has_virgl(); break;
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:     value = 1; break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:        value = 0; break;   /* RESOURCE_CREATE_BLOB is not implemented yet */
    case VIRTGPU_PARAM_HOST_VISIBLE:         value = 0; break;
    case VIRTGPU_PARAM_CROSS_DEVICE:         value = 0; break;
    case VIRTGPU_PARAM_CONTEXT_INIT:         value = virtio_gpu_has_context_init(); break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs: value = (int)supported_capset_mask(); break;
    default:                                 return -EINVAL;
    }
    if (!drm_user_range_valid(parameter->value, sizeof(int))) return -EFAULT;
    *(int *)parameter->value = value;
    return 0;
}

int64_t virtgpu_get_caps(drm_client_t *client, void *data) {
    (void)client;
    struct drm_virtgpu_get_caps *caps = data;
    if (virtio_gpu_capset_count() == 0) return -ENOSYS;
    if (caps->size == 0) return -EINVAL;
    virtio_gpu_capset_t capset;
    int index = 0;
    while (virtio_gpu_capset_info(index, &capset) && (capset.id != caps->cap_set_id || capset.max_version < caps->cap_set_ver))
        index++;
    if (index == virtio_gpu_capset_count()) return -EINVAL;
    uint32_t size = caps->size < capset.max_size ? caps->size : capset.max_size;
    if (!drm_user_range_valid(caps->addr, size)) return -EFAULT;
    return virtio_gpu_capset_read(capset.id, caps->cap_set_ver, (void *)caps->addr, size) ? 0 : -EIO;
}

int64_t virtgpu_context_init(drm_client_t *client, void *data) {
    struct drm_virtgpu_context_init *init = data;
    if (!virtio_gpu_has_context_init()) return -EINVAL;
    if (client->context_created || client->context_initialized) return -EEXIST;
    uint64_t length = (uint64_t)init->num_params * sizeof(struct drm_virtgpu_context_set_param);
    if (init->num_params && !drm_user_range_valid(init->ctx_set_params, length)) return -EFAULT;
    const struct drm_virtgpu_context_set_param *parameters = (const struct drm_virtgpu_context_set_param *)init->ctx_set_params;
    uint32_t capset_id = 0, ring_count = 0;
    for (uint32_t index = 0; index < init->num_params; index++) {
        uint64_t value = parameters[index].value;
        switch (parameters[index].param) {
        case VIRTGPU_CONTEXT_PARAM_CAPSET_ID:
            if (capset_id || value >= CAPSET_ID_LIMIT || !(supported_capset_mask() & (1ULL << value))) return -EINVAL;
            capset_id = (uint32_t)value;
            break;
        case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
            if (value > VIRTGPU_MAX_RINGS) return -EINVAL;
            ring_count = (uint32_t)value;
            break;
        case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:   /* fences complete synchronously, nothing to poll */
        case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME:
            break;
        default:
            return -EINVAL;
        }
    }
    client->context_capset_id = capset_id;
    client->ring_count = ring_count;
    client->context_initialized = 1;
    return drm_context_ensure(client);
}

int64_t virtgpu_resource_create(drm_client_t *client, void *data) {
    struct drm_virtgpu_resource_create *create = data;
    int virgl = virtio_gpu_has_virgl();
    if (!virgl && (create->depth > 1 || create->nr_samples > 1 || create->last_level > 1 ||
                   create->target != PIPE_TEXTURE_2D || create->array_size > 1)) return -EINVAL;
    if (virgl) {
        int64_t result = drm_context_ensure(client);
        if (result) return result;
    }
    gem_object_t *object = gem_object_allocate(create->size ? create->size : DRM_PAGE_SIZE);
    if (!object) return -ENOMEM;
    object->width = create->width;
    object->height = create->height;
    object->is_3d = virgl;
    object->pitch = virgl ? 0 : create->width * DRM_BYTES_PER_PIXEL;
    int created;
    if (virgl) {
        virtio_gpu_resource_3d_t parameters = {
            create->target, create->format, create->bind, create->width, create->height,
            create->depth, create->array_size, create->last_level, create->nr_samples, create->flags,
        };
        created = virtio_gpu_resource_create_3d(object->resource_id, &parameters);
    } else {
        created = virtio_gpu_resource_create_2d(object->resource_id, create->format, create->width, create->height);
    }
    int64_t result = gem_object_publish(client, object, created, &create->bo_handle);
    if (result) return result;
    create->res_handle = object->resource_id;
    create->stride = 0;
    return 0;
}

int64_t virtgpu_resource_info(drm_client_t *client, void *data) {
    struct drm_virtgpu_resource_info *info = data;
    gem_object_t *object = drm_handle_lookup(client, info->bo_handle);
    if (!object) return -ENOENT;
    info->res_handle = object->resource_id;
    info->size = (uint32_t)object->size;
    info->blob_mem = 0;
    return 0;
}

int64_t virtgpu_map(drm_client_t *client, void *data) {
    struct drm_virtgpu_map *map = data;
    gem_object_t *object = drm_handle_lookup(client, map->handle);
    if (!object) return -ENOENT;
    map->offset = object->map_offset;
    return 0;
}

/* Both transfer ioctls share one layout (drm_virtgpu_3d_transfer_to_host == _from_host). */
static int64_t transfer_3d(drm_client_t *client, const struct drm_virtgpu_3d_transfer_to_host *request, int to_host) {
    gem_object_t *object = drm_handle_lookup(client, request->bo_handle);
    if (!object) return -ENOENT;
    int64_t result = drm_context_ensure(client);
    if (result) return result;
    virtio_gpu_transfer_3d_t transfer = {
        .context_id = client->context_id,
        .resource_id = object->resource_id,
        .box = { request->box.x, request->box.y, request->box.z, request->box.w, request->box.h, request->box.d },
        .offset = request->offset,
        .level = request->level,
        .stride = request->stride,
        .layer_stride = request->layer_stride,
    };
    int done = to_host ? virtio_gpu_transfer_to_host_3d(&transfer, &object->last_fence_id)
                       : virtio_gpu_transfer_from_host_3d(&transfer, &object->last_fence_id);
    return done ? 0 : -EIO;
}

int64_t virtgpu_transfer_to_host(drm_client_t *client, void *data) {
    struct drm_virtgpu_3d_transfer_to_host *request = data;
    if (virtio_gpu_has_virgl()) return transfer_3d(client, request, 1);
    gem_object_t *object = drm_handle_lookup(client, request->bo_handle);
    if (!object) return -ENOENT;
    virtio_gpu_rectangle_t rectangle = { request->box.x, request->box.y, request->box.w, request->box.h };
    return virtio_gpu_transfer_to_host_2d(object->resource_id, &rectangle, request->offset) ? 0 : -EIO;
}

int64_t virtgpu_transfer_from_host(drm_client_t *client, void *data) {
    if (!virtio_gpu_has_virgl()) return -ENOSYS;
    return transfer_3d(client, (const struct drm_virtgpu_3d_transfer_to_host *)data, 0);
}

/* A buffer is busy while a fence it was used with is unsignalled; with synchronous submission that never lasts. */
int64_t virtgpu_wait(drm_client_t *client, void *data) {
    struct drm_virtgpu_3d_wait *wait = data;
    gem_object_t *object = drm_handle_lookup(client, wait->handle);
    if (!object) return -ENOENT;
    return object->last_fence_id > virtio_gpu_completed_fence() ? -EBUSY : 0;
}

static int64_t execbuffer_objects_check(drm_client_t *client, const struct drm_virtgpu_execbuffer *execbuffer) {
    if (!execbuffer->num_bo_handles) return 0;
    if (!drm_user_range_valid(execbuffer->bo_handles, (uint64_t)execbuffer->num_bo_handles * sizeof(uint32_t))) return -EFAULT;
    const uint32_t *handles = (const uint32_t *)execbuffer->bo_handles;
    for (uint32_t index = 0; index < execbuffer->num_bo_handles; index++)
        if (!drm_handle_lookup(client, handles[index])) return -ENOENT;
    return 0;
}

int64_t virtgpu_execbuffer(drm_client_t *client, void *data) {
    struct drm_virtgpu_execbuffer *execbuffer = data;
    if (!virtio_gpu_has_virgl()) return -ENOSYS;
    if ((execbuffer->flags & ~(uint32_t)VIRTGPU_EXECBUF_FLAGS) || execbuffer->num_in_syncobjs || execbuffer->num_out_syncobjs)
        return -EINVAL;
    int ring_index = -1;
    if (execbuffer->flags & VIRTGPU_EXECBUF_RING_IDX) {
        if (execbuffer->ring_idx >= client->ring_count) return -EINVAL;
        ring_index = (int)execbuffer->ring_idx;
    }
    if (execbuffer->size > EXECBUFFER_SIZE_MAX) return -EINVAL;
    if (execbuffer->size && !drm_user_range_valid(execbuffer->command, execbuffer->size)) return -EFAULT;
    if (execbuffer->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        vnode_t *fence = drm_file_descriptor_vnode(execbuffer->fence_fd);
        if (!fence || fence->ops != &signalled_fence_operations) return -EINVAL;
    }
    int64_t result = execbuffer_objects_check(client, execbuffer);
    if (!result) result = drm_context_ensure(client);
    if (result) return result;
    if (!staging_reserve(execbuffer->size ? execbuffer->size : 1)) return -ENOMEM;
    drm_copy(phys_to_virt(staging_physical), (const void *)execbuffer->command, execbuffer->size);

    uint64_t fence_id;
    if (!virtio_gpu_submit_3d(client->context_id, ring_index, staging_physical, execbuffer->size, &fence_id)) return -EIO;
    const uint32_t *handles = (const uint32_t *)execbuffer->bo_handles;
    for (uint32_t index = 0; index < execbuffer->num_bo_handles; index++)
        drm_handle_lookup(client, handles[index])->last_fence_id = fence_id;
    if (execbuffer->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
        int64_t file_descriptor = drm_file_descriptor_install(&signalled_fence, DRM_CLOEXEC);
        if (file_descriptor < 0) return file_descriptor;
        execbuffer->fence_fd = (int32_t)file_descriptor;
    }
    return 0;
}
