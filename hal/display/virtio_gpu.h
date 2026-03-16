/*
 * hal/virtio_gpu.h — VirtIO-GPU 2D driver public API
 *
 * Implemented in hal/virtio_gpu.c.
 * All callers (compositor, kmain) #include only this header.
 */

#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H

#include <stdint.h>

/*
 * virtio_gpu_init — scan PCI bus for VirtIO-GPU device (vendor 0x1AF4 /
 * device 0x1050), negotiate legacy transport, create a 2D resource backed
 * by the GOP framebuffer, and set it as scanout 0.
 *
 * Returns 1 on success, 0 if the device was not found or init failed.
 * Safe to call even when QEMU is launched without -device virtio-gpu-pci;
 * in that case it logs a message and returns 0.
 */
int  virtio_gpu_init(void);

/*
 * virtio_gpu_active — returns 1 if init succeeded and the driver is ready
 * to accept flush commands.
 */
int  virtio_gpu_active(void);

/*
 * virtio_gpu_flush — send TRANSFER_TO_HOST_2D + RESOURCE_FLUSH for the
 * rectangle (x, y, w, h) in screen coordinates.
 *
 * The compositor calls this with (0, 0, screen_w, screen_h) once per frame
 * after all CPU blitting is done.  The VirtIO device reads the pixel data
 * from the attached backing store (the GOP framebuffer) and pushes it to
 * the host display.
 *
 * No-op if virtio_gpu_active() == 0.
 */
void virtio_gpu_flush(int x, int y, int w, int h);

/* ── Hardware cursor (VirtIO-GPU cursorq) ──────────────────────────────────
 *
 * virtio_gpu_cursor_init — allocate cursorq (queue 1), create a 64×64 BGRA
 * cursor resource (resource_id=2).  Call after virtio_gpu_init().
 * Returns 1 on success, 0 if no GPU or OOM.
 */
int virtio_gpu_cursor_init(void);

/*
 * virtio_gpu_cursor_move — move hardware cursor to (x,y) on scanout 0.
 * No-op if cursor not initialized or GPU not active.
 */
void virtio_gpu_cursor_move(int x, int y);

/*
 * virtio_gpu_cursor_set_image — upload a 64×64 BGRA pixel buffer as cursor.
 * `pixels` must point to 64*64*4 = 16384 bytes of BGRA data.
 */
void virtio_gpu_cursor_set_image(const uint32_t *pixels);

/* ── Multi-monitor / display info ──────────────────────────────────────────
 */
#define VGPU_MAX_SCANOUTS 4

typedef struct {
    int enabled;
    int x, y, w, h;
} vgpu_display_t;

/*
 * virtio_gpu_get_displays — query display info via GET_DISPLAY_INFO.
 * Fills up to max_count entries in out[].
 * Returns the number of enabled displays found.
 */
int virtio_gpu_get_displays(vgpu_display_t *out, int max_count);

/*
 * virtio_gpu_set_scanout_ex — set scanout for a specific display index.
 * resource_id 0 = disable scanout.
 * Returns 1 on success, 0 on failure.
 */
int virtio_gpu_set_scanout_ex(int scanout_id, int resource_id,
                               int x, int y, int w, int h);

#endif /* VIRTIO_GPU_H */
