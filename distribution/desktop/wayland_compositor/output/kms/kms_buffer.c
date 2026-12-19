/* distribution/desktop/wayland_compositor/output/kms/kms_buffer.c — dumb buffers: created, mapped and wrapped for pixman, one framebuffer each. */
#include "kms.h"
#include <drm/drm_fourcc.h>
#include <string.h>
#include <sys/mman.h>

#define BITS_PER_PIXEL 32

static int buffer_map(int card, kms_buffer_t *buffer) {
    struct drm_mode_map_dumb map = { .handle = buffer->handle };
    if (kms_ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map)) return -1;
    void *pixels = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (off_t)map.offset);
    if (pixels == MAP_FAILED) return -1;
    buffer->pixels = pixels;
    return 0;
}

static int buffer_framebuffer_add(int card, kms_buffer_t *buffer, uint32_t format) {
    struct drm_mode_fb_cmd2 framebuffer = {
        .width = buffer->width, .height = buffer->height, .pixel_format = format,
        .handles = { buffer->handle }, .pitches = { buffer->pitch },
    };
    if (kms_ioctl(card, DRM_IOCTL_MODE_ADDFB2, &framebuffer)) return -1;
    buffer->framebuffer_id = framebuffer.fb_id;
    return 0;
}

/* width and height are set by the caller; format is DRM_FORMAT_XRGB8888 (scanout) or ARGB8888 (cursor). */
int kms_buffer_create(int card, kms_buffer_t *buffer, uint32_t format) {
    pixman_region32_init_rect(&buffer->stale, 0, 0, buffer->width, buffer->height);
    struct drm_mode_create_dumb create = { .width = buffer->width, .height = buffer->height, .bpp = BITS_PER_PIXEL };
    if (kms_ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create)) { kms_buffer_destroy(card, buffer); return -1; }
    buffer->handle = create.handle;
    buffer->pitch = create.pitch;
    buffer->size = create.size;
    if (buffer_map(card, buffer) < 0 || buffer_framebuffer_add(card, buffer, format) < 0) { kms_buffer_destroy(card, buffer); return -1; }
    pixman_format_code_t pixman_format = format == DRM_FORMAT_ARGB8888 ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8;
    buffer->image = pixman_image_create_bits_no_clear(pixman_format, (int)buffer->width, (int)buffer->height, buffer->pixels, (int)buffer->pitch);
    if (!buffer->image) { kms_buffer_destroy(card, buffer); return -1; }
    return 0;
}

void kms_buffer_destroy(int card, kms_buffer_t *buffer) {
    if (buffer->image) pixman_image_unref(buffer->image);
    if (buffer->pixels) munmap(buffer->pixels, buffer->size);
    if (buffer->framebuffer_id) kms_ioctl(card, DRM_IOCTL_MODE_RMFB, &buffer->framebuffer_id);
    if (buffer->handle) {
        struct drm_mode_destroy_dumb destroy = { .handle = buffer->handle };
        kms_ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    pixman_region32_fini(&buffer->stale);
    memset(buffer, 0, sizeof(*buffer));
}

int kms_buffers_create(kms_device_t *device) {
    for (int index = 0; index < KMS_BUFFER_COUNT; index++) {
        kms_buffer_t *buffer = &device->buffers[index];
        buffer->width = device->pipe.mode.hdisplay;
        buffer->height = device->pipe.mode.vdisplay;
        if (kms_buffer_create(device->card, buffer, DRM_FORMAT_XRGB8888) < 0) { kms_buffers_destroy(device); return -1; }
    }
    device->front = 0;
    return 0;
}

void kms_buffers_destroy(kms_device_t *device) {
    for (int index = 0; index < KMS_BUFFER_COUNT; index++)
        if (device->buffers[index].width) kms_buffer_destroy(device->card, &device->buffers[index]);
}
