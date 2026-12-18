/* kernel/drm/drm_private.h — state shared by the DRM core, GEM, KMS and the GPU driver (see docs/drivers/graphics.md). */
#pragma once
#include <stdint.h>
#include "vfs/vfs.h"
#include "lib/data_structures/id_table.h"
#include "lib/locks/sleep_lock.h"
#include "hal/cpu/spinlock.h"
#include "drm_uapi.h"
#include "mm/physical/page_runs.h"
#include "device/device.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/wait.h"

#define DRM_FILE_OBJECT_MAX   65536            /* objects one open file may create, and handles it may hold */
#define DRM_OBJECT_SIZE_MAX   0xFFFFF000ULL    /* virtio memory entries carry 32-bit lengths */
#define DRM_MAP_OFFSET_SHIFT  32               /* fake mmap offset of an object: its id << 32, above 4 GiB like Linux */
#define DRM_EVENT_QUEUE_SIZE  8
#define DRM_PAGE_SIZE         4096ULL
#define DRM_BYTES_PER_PIXEL   4
#define DRM_DIMENSION_MIN     32
#define DRM_DIMENSION_MAX     8192
#define DRM_CURSOR_SIZE       64               /* the one cursor size; virtio-gpu cursor resources are 64x64 */
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define NANOSECONDS_PER_SECOND 1000000000ULL
#define DRM_COMMAND_END       0xA0             /* driver ioctls use numbers DRM_COMMAND_BASE..DRM_COMMAND_END-1 */
#define DRM_IOCTL_RENDER_ALLOW  1              /* Linux DRM_RENDER_ALLOW */
#define DRM_IOCTL_MASTER        2              /* Linux DRM_MASTER: only the current master may call it */

typedef struct drm_file drm_file_t;

typedef int64_t (*drm_ioctl_handler_t)(drm_file_t *file, void *data);
typedef struct {
    uint32_t request;
    drm_ioctl_handler_t handler;
    uint32_t flags;
} drm_ioctl_descriptor_t;

typedef struct { uint32_t x, y, width, height; } drm_rectangle_t;

typedef struct {
    uint32_t width, height;                            /* preferred mode */
    uint32_t width_millimeters, height_millimeters;    /* 0 if unknown */
} drm_display_t;

/* One GEM handle: which file names the object, and with which number (Linux drm_vma_node_allow); under object_lock. */
typedef struct gem_handle_link {
    drm_file_t *file;
    uint32_t handle;
    struct gem_handle_link *next;
} gem_handle_link_t;

/* Buffer object (Linux: struct drm_gem_object + struct virtio_gpu_object); see docs/drivers/graphics.md for lifetimes. */
typedef struct gem_object {
    uint32_t id;                     /* device-wide id, picks the object by mmap offset */
    uint32_t resource_id;
    uint32_t reference_count;        /* atomic: handles, framebuffers, the dma-buf node, running ioctls; the last goes under object_lock */
    drm_file_t *owner;               /* creator, charged for the object until it is freed */
    gem_handle_link_t *handles;      /* every file handle that names the object, under object_lock */
    page_runs_t guest_memory;   /* guest pages in contiguous runs (scatter-gather); empty for host blobs */
    uint64_t host_visible_address;   /* where a mapped host blob sits in the host-visible region */
    uint64_t size;
    uint64_t last_fence_id;          /* atomic */
    uint32_t pitch;                  /* 0: layout owned by the host (3D resource) */
    uint32_t blob_mem;               /* VIRTGPU_BLOB_MEM_*, 0 for classic resources */
    uint32_t blob_flags;
    int      host_resource_created;
    int      host_visible;           /* host blob mapped into the host-visible region (RESOURCE_MAP_BLOB) */
    int      is_3d;
    vnode_t  dma_buf;                /* PRIME export node; its open files and all mappings hold references */
    int      dma_buf_holds_reference; /* under object_lock: the node holds one GEM reference while anything references it */
} gem_object_t;

typedef struct {
    uint32_t id;
    uint32_t reference_count;     /* under mode_lock: the owner's ID until RMFB/CLOSEFB, each plane showing it, each queued commit */
    drm_file_t *owner;            /* NULL for firmware or after RMFB/CLOSEFB */
    gem_object_t *object;         /* NULL for the firmware framebuffer */
    uint32_t resource_id;
    uint32_t width, height, pitch, pixel_format;
    int host_owns_contents;       /* 3D resource: flush only, no guest-to-host copy */
} drm_framebuffer_t;

/* DRM state of one open file of card0 or renderD128 (Linux struct drm_file + virtio_gpu_fpriv); locking in docs/drivers/graphics.md. */
struct drm_file {
    uint32_t reference_count;        /* atomic: 1 while active, plus one per object it created */
    uint32_t active_count;           /* atomic: the open file, each running ioctl and queued commit; at 0 handles and context go */
    int      render_node;
    int      universal_planes;
    int      atomic_modeset;
    int      cursor_plane_hotspot;   /* Linux supports_virtualized_cursor_plane */
    int      was_master;             /* Linux was_master: the opener may take master back without root */
    int32_t  opener_process_id;
    uint32_t magic;                  /* Linux file_priv->magic from GET_MAGIC, 0 = none; under master_lock */
    id_table_t handles;              /* GEM handle -> gem_object_t, under object_lock */
    sleep_lock_t handle_lock;        /* one handle change at a time, so the first open and last close of an object pair up */
    uint32_t object_count;           /* atomic: objects it created that still exist */
    uint64_t memory_bytes;           /* atomic: guest memory of those objects */
    sleep_lock_t context_lock;       /* creation of the virgl context sleeps */
    uint32_t context_id;
    int      context_created;        /* set under context_lock, read atomically */
    int      context_initialized;
    uint32_t context_capset_id;
    uint32_t ring_count;
    spinlock_t event_lock;            /* the event ring and reservations below */
    struct drm_event_vblank events[DRM_EVENT_QUEUE_SIZE];
    uint32_t event_head;
    uint32_t event_count;
    uint32_t reserved_events;
    linux_wait_queue_t event_queue;   /* woken when an event is queued */
};

/* Linux struct drm_driver: everything the DRM core needs from the GPU driver. */
typedef struct {
    const char *name, *date, *description;
    int32_t version_major, version_minor, version_patchlevel;
    const drm_ioctl_descriptor_t *ioctls;      /* the driver's ioctl number n sits at ioctls[n - DRM_COMMAND_BASE] */
    uint32_t ioctl_count;
    uint32_t firmware_resource_id;             /* resource that shows the boot framebuffer */
    int      display_only;
    int      (*probe)(void);
    device_t *(*device)(void);   /* the driver's device, the parent of drm/card0 in /sys */
    void     (*display)(drm_display_t *display);
    int64_t  (*file_open)(drm_file_t *file);
    void     (*file_release)(drm_file_t *file);
    uint32_t (*resource_id_allocate)(void);
    int      (*dumb_create)(gem_object_t *object, uint32_t width, uint32_t height);
    int      (*object_backing_attach)(gem_object_t *object);
    int64_t  (*object_open)(drm_file_t *file, gem_object_t *object);
    void     (*object_close)(drm_file_t *file, gem_object_t *object);
    void     (*object_free)(gem_object_t *object);
    int      (*cursor)(uint32_t output, gem_object_t *image, const struct drm_mode_cursor2 *request);
    uint32_t (*outputs)(drm_display_t *displays, int refresh);
    int      (*output_set)(uint32_t output, uint32_t resource_id, const drm_rectangle_t *rectangle);
    int      (*scanout_set)(uint32_t resource_id, const drm_rectangle_t *rectangle);    /* resource 0 disables */
    int      (*framebuffer_flush)(const drm_framebuffer_t *framebuffer, const drm_rectangle_t *rectangle);
} drm_driver_t;

/* Linux struct drm_device: the one GPU behind card0 and renderD128. */
typedef struct {
    const drm_driver_t *driver;
    sleep_lock_t master_lock;     /* Linux master_mutex: master changes, was_master and magic_map */
    drm_file_t *master;           /* Linux dev->master: the one primary-node file allowed to modeset; read atomically */
    id_table_t magic_map;         /* Linux master->magic_map: GET_MAGIC tokens waiting for AUTH_MAGIC */
} drm_device_t;

extern drm_device_t drm_device;

/* drm.c: helpers, files, events */
void drm_copy(void *destination, const void *source, uint64_t length);
void drm_zero(void *destination, uint64_t length);
int64_t drm_file_descriptor_install(vnode_t *vnode, uint32_t flags);
/* The node behind a descriptor if it has these operations, referenced for the caller; 0, -EBADF or -EINVAL. */
int64_t drm_file_descriptor_vnode(int32_t file_descriptor, const vnode_ops_t *operations, vnode_t **vnode);
drm_file_t *drm_master(void);
void drm_file_get(drm_file_t *file);
void drm_file_put(drm_file_t *file);
void drm_file_activate(drm_file_t *file);   /* the caller already holds an active reference */
/* Events are queued and reserved under mode_lock only, so a free slot seen there stays free (readers only add room). */
int  drm_event_space_available(drm_file_t *file, uint32_t count);   /* room for count more events */
void drm_event_reserve(drm_file_t *file);
void drm_event_unreserve(drm_file_t *file);
void drm_event_queue(drm_file_t *file, const struct drm_event_vblank *event);

/* drm_gem.c: buffer objects, handles, mmap offsets, PRIME */
int64_t gem_object_create(drm_file_t *owner, uint64_t size, int with_guest_memory, gem_object_t **created);
void gem_object_reference(gem_object_t *object);
void gem_object_release(gem_object_t *object);
uint64_t gem_object_map_offset(const gem_object_t *object);
int64_t gem_object_publish(drm_file_t *file, gem_object_t *object, uint32_t *handle);
gem_object_t *gem_object_lookup(drm_file_t *file, uint32_t handle);
int  drm_handle_exists(drm_file_t *file, uint32_t handle);
int64_t drm_handle_create(drm_file_t *file, gem_object_t *object, uint32_t *handle);
int64_t drm_handle_duplicate(drm_file_t *file, gem_object_t *object, uint32_t *handle);
int64_t drm_handle_close(drm_file_t *file, uint32_t handle);
void drm_handles_release(drm_file_t *file);
vnode_t *drm_gem_mmap_redirect(drm_file_t *file, uint64_t *offset, int *error);
int64_t drm_prime_handle_to_fd(drm_file_t *file, void *data);
int64_t drm_prime_fd_to_handle(drm_file_t *file, void *data);
int64_t drm_gem_close(drm_file_t *file, void *data);

/* drm_mode.c: KMS */
int64_t drm_mode_getproperty(drm_file_t *file, void *data);
int64_t drm_mode_getpropblob(drm_file_t *file, void *data);
int64_t drm_mode_getfb(drm_file_t *file, void *data);
int64_t drm_mode_getplaneresources(drm_file_t *file, void *data);
int64_t drm_mode_getplane(drm_file_t *file, void *data);
int64_t drm_mode_setplane(drm_file_t *file, void *data);
int64_t drm_mode_obj_getproperties(drm_file_t *file, void *data);
int64_t drm_mode_atomic(drm_file_t *file, void *data);
int64_t drm_mode_createpropblob(drm_file_t *file, void *data);
int64_t drm_mode_destroypropblob(drm_file_t *file, void *data);
int64_t drm_mode_getfb2(drm_file_t *file, void *data);
void drm_hotplug_notify(void);
/* Interrupt context: the driver reports a display change; the display worker reprobes the outputs. */
void drm_mode_outputs_changed(void);
void drm_file_deactivate(drm_file_t *file);
int64_t drm_wait_vblank(drm_file_t *file, void *data);
int64_t drm_mode_cursor(drm_file_t *file, void *data);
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
int64_t drm_mode_closefb(drm_file_t *file, void *data);
int64_t drm_mode_rmfb(drm_file_t *file, void *data);
int64_t drm_mode_page_flip(drm_file_t *file, void *data);
int64_t drm_mode_dirtyfb(drm_file_t *file, void *data);

/* drm_virtgpu.c: the virtio-gpu driver (Linux virtgpu_drv.c, virtgpu_ioctl.c, virtgpu_gem.c) */
extern const drm_driver_t firmware_driver, virtgpu_driver;
