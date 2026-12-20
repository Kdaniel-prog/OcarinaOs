/* distribution/desktop/wayland_compositor/output/kms/kms_frame.c — frames are drawn straight into a dumb buffer: the one on the screen while they are sparse, a second one that flips while they come back to back (docs/desktop/compositor.md#output). */
#include "kms.h"
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define BACK_TO_BACK_MILLISECONDS     33     /* a frame within two refreshes of the last one is motion: it flips instead of tearing */
#define BACK_BUFFER_IDLE_MILLISECONDS 1000   /* a second without frames gives the second buffer back */
#define DIRTY_CLIP_LIMIT              32     /* more damage rectangles go out as their bounding box */

/* The second buffer starts as a copy of the screen, so only the damage is drawn into it. */
static kms_buffer_t *back_buffer_create(kms_device_t *device) {
    const kms_buffer_t *front = &device->buffers[device->front];
    kms_buffer_t *back = &device->buffers[!device->front];
    back->width = front->width;
    back->height = front->height;
    if (kms_buffer_create(device->card, back, DRM_FORMAT_XRGB8888) < 0) return NULL;
    memcpy(back->pixels, front->pixels, front->size);
    pixman_region32_copy(&back->stale, &front->stale);
    return back;
}

static int back_buffer_release(void *data) {
    kms_device_t *device = data;
    kms_buffer_t *back = &device->buffers[!device->front];
    if (!back->width || device->frame_waiting || device->frame_in_flight) return 0;
    kms_buffer_destroy(device->card, back);
    device->drawn = device->front;
    return 0;
}

int kms_frame_initialize(kms_device_t *device) {
    device->back_release_timer = wl_event_loop_add_timer(device->compositor->loop, back_buffer_release, device);
    return device->back_release_timer ? 0 : -1;
}

static kms_buffer_t *frame_target(kms_device_t *device) {
    uint32_t now = compositor_time_milliseconds();
    int back_to_back = now - device->last_frame_time < BACK_TO_BACK_MILLISECONDS;
    device->last_frame_time = now;
    kms_buffer_t *back = &device->buffers[!device->front];
    if (back->width || (back_to_back && back_buffer_create(device))) return back;
    return &device->buffers[device->front];
}

/* The damage joins what each buffer missed; the target's share is what this frame draws. */
pixman_image_t *kms_frame_begin(compositor_t *compositor, pixman_region32_t *damage) {
    (void)compositor;
    kms_device_t *device = &kms_device;
    if (!device->connected || (!device->master && kms_master_regain(device) < 0)) return NULL;
    kms_buffer_t *target = frame_target(device);
    device->drawn = (int)(target - device->buffers);
    for (int index = 0; index < KMS_BUFFER_COUNT; index++) {
        kms_buffer_t *buffer = &device->buffers[index];
        if (buffer->width) pixman_region32_union(&buffer->stale, &buffer->stale, damage);
    }
    pixman_region32_copy(damage, &target->stale);
    pixman_region32_clear(&target->stale);
    return target->image;
}

/* A frame drawn into the buffer on the screen: DIRTYFB pushes the damage out (virtio-gpu copies it to the host then). */
static void screen_update(kms_device_t *device, pixman_region32_t *damage) {
    static int reported;
    if (device->dirty_not_needed) return;
    struct drm_clip_rect clips[DIRTY_CLIP_LIMIT];
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(damage, &count);
    if (count > DIRTY_CLIP_LIMIT) { boxes = pixman_region32_extents(damage); count = 1; }
    for (int index = 0; index < count; index++)
        clips[index] = (struct drm_clip_rect){ (uint16_t)boxes[index].x1, (uint16_t)boxes[index].y1,
                                               (uint16_t)boxes[index].x2, (uint16_t)boxes[index].y2 };
    struct drm_mode_fb_dirty_cmd dirty = { .fb_id = device->buffers[device->front].framebuffer_id,
                                           .num_clips = (uint32_t)count, .clips_ptr = (uintptr_t)clips };
    int64_t result = kms_ioctl(device->card, DRM_IOCTL_MODE_DIRTYFB, &dirty);
    if (result == -ENOSYS) device->dirty_not_needed = 1;   /* Linux: the driver scans the buffer out as it is */
    else if (result == -EACCES) kms_master_lost(device);
    else if (result && !reported++) fprintf(stderr, "[wayland] KMS: DIRTYFB failed: %s\n", strerror((int)-result));
}

/* The buffer on the screen only needs its damage pushed out; the other one, or a modeset, goes through a commit. */
void kms_present(compositor_t *compositor, pixman_region32_t *damage) {
    kms_device_t *device = &kms_device;
    if (device->buffers[!device->front].width) wl_event_source_timer_update(device->back_release_timer, BACK_BUFFER_IDLE_MILLISECONDS);
    if (device->drawn == device->front && !device->modeset_needed) {
        screen_update(device, damage);
        output_presented_after_refresh(compositor);
        return;
    }
    device->frame_waiting = 1;
    kms_commit_next(device);
}
