/* kernel/drm/drm_private.h — state shared by the DRM core, GEM, KMS and virtio-gpu ioctl files (see docs/drivers/graphics.md). */
#pragma once
#include <stdint.h>
#include "vfs/vfs.h"
#include "lib/id_table.h"
#include "lib/sleep_lock.h"
#include "drm_uapi.h"
#include "display/virtio_gpu.h"
#include "linux/linux_uapi.h"
#include "linux/wait.h"

#define DRM_FILE_OBJECT_MAX   65536            /* objects one open file may create, and handles it may hold */
#define DRM_OBJECT_SIZE_MAX   0xFFFFF000ULL    /* virtio memory entries carry 32-bit lengths */
#define DRM_MAP_OFFSET_SHIFT  32               /* fake mmap offset of an object: its id << 32, above 4 GiB like Linux */
#define DRM_EVENT_QUEUE_SIZE  8
#define DRM_PAGE_SIZE         4096ULL
#define DRM_BYTES_PER_PIXEL   4
#define DRM_DIMENSION_MIN     32
#define DRM_DIMENSION_MAX     8192
#define MICROSECONDS_PER_SECOND 1000000ULL

typedef struct drm_file drm_file_t;

/* One GEM handle: which file names the object, and with which number (Linux drm_vma_node_allow). */
typedef struct gem_handle_link {
    drm_file_t *file;
    uint32_t handle;
    struct gem_handle_link *next;
} gem_handle_link_t;

/* Buffer object (Linux: struct drm_gem_object + struct virtio_gpu_object); see docs/drivers/graphics.md for lifetimes. */
typedef struct gem_object {
    uint32_t id;                     /* device-wide id, picks the object by mmap offset */
    uint32_t resource_id;
    uint32_t reference_count;        /* handles, framebuffers, dma-buf files and mappings, running ioctls */
    drm_file_t *owner;               /* creator, charged for the object until it is freed */
    gem_handle_link_t *handles;      /* every file handle that names the object */
    virtio_gpu_memory_runs_t guest_memory;   /* guest pages in contiguous runs (scatter-gather); empty for host blobs */
    uint64_t host_visible_address;   /* where a mapped host blob sits in the host-visible region */
    uint64_t size;
    uint64_t last_fence_id;
    uint32_t pitch;                  /* 0: layout owned by the host (3D resource) */
    uint32_t blob_mem;               /* VIRTGPU_BLOB_MEM_*, 0 for classic resources */
    uint32_t blob_flags;
    int      host_resource_created;
    int      host_visible;           /* host blob mapped into the host-visible region (RESOURCE_MAP_BLOB) */
    int      is_3d;
    vnode_t  dma_buf;                /* PRIME export node; its open files and all mappings hold references */
} gem_object_t;

/* DRM state of one open file of card0 or renderD128 (Linux struct drm_file + virtio_gpu_fpriv). */
struct drm_file {
    uint32_t reference_count;        /* 1 while active, plus one per object it created */
    uint32_t active_count;           /* the open file plus each running ioctl; at 0 handles and context go away */
    int      render_node;
    int      was_master;             /* Linux was_master: the opener may take master back without root */
    int32_t  opener_process_id;
    uint32_t magic;                  /* Linux file_priv->magic from GET_MAGIC, 0 = none */
    id_table_t handles;              /* GEM handle -> gem_object_t */
    uint32_t object_count;           /* objects it created that still exist */
    uint64_t memory_bytes;           /* guest memory of those objects */
    sleep_lock_t context_lock;       /* creation of the virgl context sleeps */
    uint32_t context_id;
    int      context_created;
    int      context_initialized;
    uint32_t context_capset_id;
    uint32_t ring_count;
    struct drm_event_vblank events[DRM_EVENT_QUEUE_SIZE];
    uint32_t event_head;
    uint32_t event_count;
    linux_wait_queue_t event_queue;   /* woken when an event is queued */
};

/* drm.c: helpers, files, events */
void drm_copy(void *destination, const void *source, uint64_t length);
void drm_zero(void *destination, uint64_t length);
uint64_t drm_monotonic_microseconds(void);
int64_t drm_file_descriptor_install(vnode_t *vnode, uint32_t flags);
vnode_t *drm_file_descriptor_vnode(int32_t file_descriptor);
void drm_file_put(drm_file_t *file);
int  drm_event_space_available(const drm_file_t *file);
void drm_event_queue(drm_file_t *file, const struct drm_event_vblank *event);

/* drm_gem.c: buffer objects, handles, mmap offsets, PRIME; scatter-gather page runs (not zeroed) for objects and staging */
int  drm_memory_runs_allocate(virtio_gpu_memory_runs_t *memory, uint64_t page_count);
void drm_memory_runs_free(virtio_gpu_memory_runs_t *memory);
int64_t gem_object_create(drm_file_t *owner, uint64_t size, int with_guest_memory, gem_object_t **created);
void gem_object_reference(gem_object_t *object);
void gem_object_release(gem_object_t *object);
uint64_t gem_object_map_offset(const gem_object_t *object);
int64_t gem_object_publish(drm_file_t *file, gem_object_t *object, uint32_t *handle);
gem_object_t *gem_object_lookup(drm_file_t *file, uint32_t handle);
int  drm_handle_exists(drm_file_t *file, uint32_t handle);
int64_t drm_handle_create(drm_file_t *file, gem_object_t *object, uint32_t *handle);
int64_t drm_handle_close(drm_file_t *file, uint32_t handle);
void drm_handles_release(drm_file_t *file);
vnode_t *drm_gem_mmap_redirect(drm_file_t *file, uint64_t *offset, int *error);
int64_t drm_prime_handle_to_fd(drm_file_t *file, void *data);
int64_t drm_prime_fd_to_handle(drm_file_t *file, void *data);
int64_t drm_gem_close(drm_file_t *file, void *data);

/* drm_mode.c: KMS */
void drm_mode_initialize(void);
void drm_mode_file_release(drm_file_t *file);
int64_t drm_mode_create_dumb(drm_file_t *file, void *data);
int64_t drm_mode_map_dumb(drm_file_t *file, void *data);
int64_t drm_mode_destroy_dumb(drm_file_t *file, void *data);
int64_t drm_mode_getresources(drm_file_t *file, void *data);
int64_t drm_mode_getcrtc(drm_file_t *file, void *data);
int64_t drm_mode_setcrtc(drm_file_t *file, void *data);
int64_t drm_mode_getencoder(drm_file_t *file, void *data);
int64_t drm_mode_getconnector(drm_file_t *file, void *data);
int64_t drm_mode_addfb(drm_file_t *file, void *data);
int64_t drm_mode_addfb2(drm_file_t *file, void *data);
int64_t drm_mode_rmfb(drm_file_t *file, void *data);
int64_t drm_mode_page_flip(drm_file_t *file, void *data);
int64_t drm_mode_dirtyfb(drm_file_t *file, void *data);

/* drm_virtgpu.c: virtio-gpu driver ioctls and object callbacks (Linux virtgpu_ioctl.c, virtgpu_gem.c) */
int64_t virtgpu_object_open(drm_file_t *file, gem_object_t *object);
void virtgpu_object_close(drm_file_t *file, gem_object_t *object);
void virtgpu_object_free(gem_object_t *object);
int64_t virtgpu_file_open(drm_file_t *file);
void virtgpu_file_release(drm_file_t *file);
int64_t virtgpu_map(drm_file_t *file, void *data);
int64_t virtgpu_execbuffer(drm_file_t *file, void *data);
int64_t virtgpu_getparam(drm_file_t *file, void *data);
int64_t virtgpu_resource_create(drm_file_t *file, void *data);
int64_t virtgpu_resource_info(drm_file_t *file, void *data);
int64_t virtgpu_transfer_from_host(drm_file_t *file, void *data);
int64_t virtgpu_transfer_to_host(drm_file_t *file, void *data);
int64_t virtgpu_wait(drm_file_t *file, void *data);
int64_t virtgpu_get_caps(drm_file_t *file, void *data);
int64_t virtgpu_context_init(drm_file_t *file, void *data);
int64_t virtgpu_resource_create_blob(drm_file_t *file, void *data);
