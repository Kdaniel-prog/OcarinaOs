/* kernel/drm/drm_private.h — state shared by the DRM core, KMS and virtio-gpu ioctl files (see docs/drivers/graphics.md). */
#pragma once
#include <stdint.h>
#include "vfs/vfs.h"
#include "drm_uapi.h"
#include "linux/wait.h"

/* Linux errno values */
#define ENOENT      2
#define EIO         5
#define EBADF       9
#define EAGAIN      11
#define ENOMEM      12
#define EACCES      13
#define EFAULT      14
#define EBUSY       16
#define EEXIST      17
#define EINVAL      22
#define EMFILE      24
#define ENOSPC      28
#define ENOSYS      38
#define EOPNOTSUPP  95

#define DRM_CLIENT_MAX        8
#define DRM_HANDLE_MAX        64
#define DRM_OBJECT_MAX        128
#define DRM_EVENT_QUEUE_SIZE  8
#define DRM_PAGE_SIZE         4096ULL
#define DRM_BYTES_PER_PIXEL   4
#define DRM_DIMENSION_MIN     32
#define DRM_DIMENSION_MAX     8192
#define MICROSECONDS_PER_SECOND 1000000ULL
#define POLLIN                0x001
#define POLLOUT               0x004

/* Buffer object (Linux: struct drm_gem_object + struct virtio_gpu_object). */
typedef struct gem_object {
    uint32_t resource_id;
    uint32_t reference_count;
    uint64_t physical_address;       /* guest pages, or the blob's place in the host-visible region; 0: not mappable */
    uint64_t size;
    uint64_t map_offset;
    uint64_t last_fence_id;
    uint32_t pitch;                  /* 0: layout owned by the host (3D resource) */
    uint32_t blob_mem;               /* VIRTGPU_BLOB_MEM_*, 0 for classic resources */
    uint32_t blob_flags;
    int      host_resource_created;
    int      host_visible;           /* host blob mapped into the host-visible region (RESOURCE_MAP_BLOB) */
    int      is_3d;
    vnode_t  dma_buf;                /* PRIME export node; its open files and all mappings hold references */
} gem_object_t;

/* Per-process DRM state (Linux keeps it per open file; see docs/drivers/graphics.md). */
typedef struct drm_client {
    int      in_use;
    uint64_t process_id;
    int      open_count;
    uint32_t context_id;
    int      context_created;
    int      context_initialized;
    uint32_t context_capset_id;
    uint32_t ring_count;
    gem_object_t *handles[DRM_HANDLE_MAX];
    struct drm_event_vblank events[DRM_EVENT_QUEUE_SIZE];
    uint32_t event_head;
    uint32_t event_count;
    linux_wait_queue_t event_queue;   /* woken when an event is queued */
} drm_client_t;

/* drm.c: helpers */
void drm_copy(void *destination, const void *source, uint64_t length);
void drm_zero(void *destination, uint64_t length);
uint64_t drm_monotonic_microseconds(void);
gem_object_t *gem_object_allocate(uint64_t size, int with_guest_memory);
gem_object_t *gem_object_at(int slot);
void gem_object_reference(gem_object_t *object);
void gem_object_release(gem_object_t *object);
int64_t gem_object_publish(drm_client_t *client, gem_object_t *object, int host_resource_created, uint32_t *handle);
gem_object_t *drm_handle_lookup(drm_client_t *client, uint32_t handle);
int64_t drm_handle_create(drm_client_t *client, gem_object_t *object, uint32_t *handle);
int64_t drm_handle_close(drm_client_t *client, uint32_t handle);
int64_t drm_context_ensure(drm_client_t *client);
int64_t drm_file_descriptor_install(vnode_t *vnode, uint32_t flags);
vnode_t *drm_file_descriptor_vnode(int32_t file_descriptor);
void drm_event_queue(drm_client_t *client, const struct drm_event_vblank *event);

/* drm_mode.c: KMS */
void drm_mode_initialize(void);
void drm_mode_client_release(drm_client_t *client);
int64_t drm_mode_create_dumb(drm_client_t *client, void *data);
int64_t drm_mode_map_dumb(drm_client_t *client, void *data);
int64_t drm_mode_destroy_dumb(drm_client_t *client, void *data);
int64_t drm_mode_getresources(drm_client_t *client, void *data);
int64_t drm_mode_getcrtc(drm_client_t *client, void *data);
int64_t drm_mode_setcrtc(drm_client_t *client, void *data);
int64_t drm_mode_getencoder(drm_client_t *client, void *data);
int64_t drm_mode_getconnector(drm_client_t *client, void *data);
int64_t drm_mode_addfb(drm_client_t *client, void *data);
int64_t drm_mode_addfb2(drm_client_t *client, void *data);
int64_t drm_mode_rmfb(drm_client_t *client, void *data);
int64_t drm_mode_page_flip(drm_client_t *client, void *data);
int64_t drm_mode_dirtyfb(drm_client_t *client, void *data);

/* drm_virtgpu.c: virtio-gpu driver ioctls */
int64_t virtgpu_map(drm_client_t *client, void *data);
int64_t virtgpu_execbuffer(drm_client_t *client, void *data);
int64_t virtgpu_getparam(drm_client_t *client, void *data);
int64_t virtgpu_resource_create(drm_client_t *client, void *data);
int64_t virtgpu_resource_info(drm_client_t *client, void *data);
int64_t virtgpu_transfer_from_host(drm_client_t *client, void *data);
int64_t virtgpu_transfer_to_host(drm_client_t *client, void *data);
int64_t virtgpu_wait(drm_client_t *client, void *data);
int64_t virtgpu_get_caps(drm_client_t *client, void *data);
int64_t virtgpu_context_init(drm_client_t *client, void *data);
int64_t virtgpu_resource_create_blob(drm_client_t *client, void *data);
