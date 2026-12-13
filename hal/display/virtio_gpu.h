/* hal/display/virtio_gpu.h — VirtIO-GPU driver: 2D scanout and virgl 3D commands (see docs/drivers/graphics.md). */
#pragma once
#include <stdint.h>
#include "bus/pci.h"

#define VIRTIO_GPU_FIRMWARE_RESOURCE_ID 1   /* resource backed by the firmware (GOP) framebuffer */
#define VIRTIO_GPU_FIRST_FREE_RESOURCE_ID 16
#define VIRTIO_GPU_MAX_CAPSETS 8
#define VIRTIO_GPU_CHAIN_MAX 1024           /* descriptors per command, QEMU's VIRTQUEUE_MAX_SIZE */

/* Pixel formats (virtio spec 5.7.6.8) */
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2

typedef struct { uint32_t x, y, width, height; } virtio_gpu_rectangle_t;
typedef struct { uint32_t x, y, z, width, height, depth; } virtio_gpu_box_t;

typedef struct {
    uint32_t id;
    uint32_t max_version;
    uint32_t max_size;
} virtio_gpu_capset_t;

/* Arguments of RESOURCE_CREATE_3D, named as in the virtio spec. */
typedef struct {
    uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags;
} virtio_gpu_resource_3d_t;

typedef struct {
    uint32_t context_id;
    uint32_t resource_id;
    virtio_gpu_box_t box;
    uint64_t offset;
    uint32_t level, stride, layer_stride;
} virtio_gpu_transfer_3d_t;

typedef struct {
    uint32_t width, height;           /* preferred mode of scanout 0 */
    uint32_t width_millimeters, height_millimeters;   /* from EDID, 0 if unknown */
} virtio_gpu_display_t;

/* A run of physically contiguous guest pages; first_page is its page index inside the resource. */
typedef struct {
    uint64_t physical_address;
    uint64_t page_count;
    uint64_t first_page;
} virtio_gpu_memory_run_t;

#define VIRTIO_GPU_PAGE_SIZE      4096
#define VIRTIO_GPU_RUNS_PER_CHUNK (VIRTIO_GPU_PAGE_SIZE / sizeof(virtio_gpu_memory_run_t))

/* Guest memory as scatter-gather runs in order (one virtio memory entry each), kept in page-sized chunks like a Linux
   sg_table, so even a fragmented system needs no large contiguous block to describe a big buffer. */
typedef struct {
    virtio_gpu_memory_run_t **chunks;
    uint32_t run_count;
    uint32_t chunk_capacity;
} virtio_gpu_memory_runs_t;

static inline virtio_gpu_memory_run_t *virtio_gpu_memory_run(const virtio_gpu_memory_runs_t *memory, uint32_t index) {
    return &memory->chunks[index / VIRTIO_GPU_RUNS_PER_CHUNK][index % VIRTIO_GPU_RUNS_PER_CHUNK];
}

/* Arguments of RESOURCE_CREATE_BLOB; guest_memory is empty for host-only blobs. */
typedef struct {
    uint32_t context_id, blob_mem, blob_flags;
    uint64_t blob_id, size;
    virtio_gpu_memory_runs_t guest_memory;
} virtio_gpu_blob_t;

/* Device setup. All other calls return 1 on success and 0 on failure. */
int  virtio_gpu_init(void);
int  virtio_gpu_active(void);
int  virtio_gpu_has_virgl(void);
int  virtio_gpu_has_context_init(void);
int  virtio_gpu_has_resource_blob(void);
/* Host-visible shared memory region (VIRTIO_GPU_SHM_ID_HOST_VISIBLE): physical base and size; 0 when absent. */
int  virtio_gpu_host_visible_region(uint64_t *physical_address, uint64_t *size);
const pci_device_t *virtio_gpu_pci_device(void);
void virtio_gpu_display(virtio_gpu_display_t *display);
int  virtio_gpu_capset_count(void);
int  virtio_gpu_capset_info(int index, virtio_gpu_capset_t *capset);
int  virtio_gpu_capset_read(uint32_t capset_id, uint32_t version, void *destination, uint32_t size);
/* 1 once the command carrying fence_id has been answered by the device. */
int  virtio_gpu_fence_signalled(uint64_t fence_id);

/* Resources (2D and 3D). */
uint32_t virtio_gpu_resource_id_allocate(void);
int virtio_gpu_resource_create_2d(uint32_t resource_id, uint32_t format, uint32_t width, uint32_t height);
int virtio_gpu_resource_create_3d(uint32_t resource_id, const virtio_gpu_resource_3d_t *parameters);
int virtio_gpu_resource_attach_backing(uint32_t resource_id, const virtio_gpu_memory_runs_t *memory);
int virtio_gpu_resource_unref(uint32_t resource_id);
int virtio_gpu_set_scanout(uint32_t scanout_id, uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle);
int virtio_gpu_transfer_to_host_2d(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle, uint64_t offset);
int virtio_gpu_resource_flush(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle);

/* virgl 3D contexts. Fenced calls return when the host has signalled the fence. */
int virtio_gpu_context_create(uint32_t context_id, uint32_t capset_id, const char *debug_name);
int virtio_gpu_context_destroy(uint32_t context_id);
int virtio_gpu_context_attach_resource(uint32_t context_id, uint32_t resource_id);
int virtio_gpu_context_detach_resource(uint32_t context_id, uint32_t resource_id);
int virtio_gpu_transfer_to_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id);
int virtio_gpu_transfer_from_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id);
/* Arguments of SUBMIT_3D: the command stream lies in commands (size bytes, from its first page on). */
typedef struct {
    uint32_t context_id;
    int      ring_index;              /* < 0: the context's default ring */
    const virtio_gpu_memory_runs_t *commands;
    uint32_t size;
} virtio_gpu_submission_t;

int virtio_gpu_submit_3d(const virtio_gpu_submission_t *submission, uint64_t *fence_id);

/* Blob resources (VIRTIO_GPU_F_RESOURCE_BLOB); map_blob places a host blob at offset in the host-visible region. */
int virtio_gpu_resource_create_blob(uint32_t resource_id, const virtio_gpu_blob_t *blob);
int virtio_gpu_resource_map_blob(uint32_t resource_id, uint64_t offset);
int virtio_gpu_resource_unmap_blob(uint32_t resource_id);
