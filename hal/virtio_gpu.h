/*
 * hal/virtio_gpu.h — VirtIO-GPU 2D driver public API
 *
 * Implemented in hal/virtio_gpu.c.
 * All callers (compositor, kmain) #include only this header.
 */

#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H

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

#endif /* VIRTIO_GPU_H */
