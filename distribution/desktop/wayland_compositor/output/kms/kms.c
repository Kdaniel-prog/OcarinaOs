/* distribution/desktop/wayland_compositor/output/kms/kms.c — KMS output on the chosen /dev/dri/cardN: device set-up, DRM master, flip events (docs/desktop/compositor.md#output). */
#include "kms.h"
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EVENT_BUFFER_SIZE         1024
#define DEFAULT_CURSOR_SIZE       64
#define MILLIHERTZ_PER_HERTZ      1000

kms_device_t kms_device;

static output_backend_t kms_backend = { NULL, kms_frame_begin, kms_present, kms_cursor_update };   /* named after the chosen card */

int64_t kms_ioctl(int card, unsigned long request, void *argument) {
    int result;
    do result = ioctl(card, request, argument);
    while (result < 0 && errno == EINTR);
    return result < 0 ? -errno : 0;
}

uint64_t kms_capability(int card, uint64_t which, uint64_t fallback) {
    struct drm_get_cap request = { .capability = which };
    return kms_ioctl(card, DRM_IOCTL_GET_CAP, &request) == 0 ? request.value : fallback;
}

void kms_display_restart(kms_device_t *device) {
    device->modeset_needed = 1;
    device->cursor_dirty = 1;
    device->cursor.image_dirty = 1;
    for (int index = 0; index < KMS_BUFFER_COUNT; index++) {
        kms_buffer_t *buffer = &device->buffers[index];
        if (!buffer->width) continue;
        pixman_region32_reset(&buffer->stale, &(pixman_box32_t){ 0, 0, (int32_t)buffer->width, (int32_t)buffer->height });
    }
    output_damage_whole(device->compositor);
}

/* Init starts the compositor after the boot's DRM test has exited (docs/kernel/init.md), so the card is free. */
static int64_t master_acquire(kms_device_t *device) {
    int64_t result = kms_ioctl(device->card, DRM_IOCTL_SET_MASTER, NULL);
    if (result) return result;
    device->master = 1;
    fprintf(stderr, "[wayland] KMS: DRM master acquired\n");
    return 0;
}

void kms_master_lost(kms_device_t *device) {
    if (device->master) fprintf(stderr, "[wayland] KMS: DRM master lost, the screen waits until it is back\n");
    device->master = 0;
}

int kms_master_regain(kms_device_t *device) {
    if (master_acquire(device)) return -1;
    kms_display_restart(device);
    return 0;
}

/* Flip events of our commits; a read may carry several. */
static int card_readable(int card, uint32_t mask, void *data) {
    (void)mask;
    char buffer[EVENT_BUFFER_SIZE];
    ssize_t length;
    while ((length = read(card, buffer, sizeof(buffer))) > 0)
        for (ssize_t offset = 0; offset + (ssize_t)sizeof(struct drm_event) <= length;) {
            const struct drm_event *event = (const struct drm_event *)(buffer + offset);
            if (event->length < sizeof(*event)) break;
            if (event->type == DRM_EVENT_FLIP_COMPLETE) kms_flip_completed(data);
            offset += event->length;
        }
    return 0;
}

/* Two ARGB buffers of the size the driver allows; without them the frame draws the pointer. */
static void cursor_initialize(kms_device_t *device) {
    kms_cursor_t *cursor = &device->cursor;
    cursor->legacy = !device->atomic;
    if (device->atomic && !device->pipe.cursor.id) return;
    for (int index = 0; index < KMS_BUFFER_COUNT; index++) {
        cursor->buffers[index].width = (uint32_t)kms_capability(device->card, DRM_CAP_CURSOR_WIDTH, DEFAULT_CURSOR_SIZE);
        cursor->buffers[index].height = (uint32_t)kms_capability(device->card, DRM_CAP_CURSOR_HEIGHT, DEFAULT_CURSOR_SIZE);
        if (kms_buffer_create(device->card, &cursor->buffers[index], DRM_FORMAT_ARGB8888) < 0) return;
    }
    cursor->supported = 1;
}

static int device_open(kms_device_t *device, int accept_firmware) {
    if (kms_card_choose(device, accept_firmware) < 0) return -1;
    int64_t master = master_acquire(device);
    if (master) fprintf(stderr, "[wayland] KMS: cannot become DRM master of %s: %s\n", device->path, strerror((int)-master));
    if (!master && kms_buffers_create(device) == 0) return 0;
    close(device->card);
    return -1;
}

static int device_events_initialize(kms_device_t *device) {
    struct wl_event_loop *loop = device->compositor->loop;
    if (kms_frame_initialize(device) < 0 || !wl_event_loop_add_fd(loop, device->card, WL_EVENT_READABLE, card_readable, device)) return -1;
    if (kms_hotplug_initialize(device) < 0) fprintf(stderr, "[wayland] KMS: no uevent socket, displays plugged in later stay dark\n");
    return 0;
}

void kms_output_mode_apply(kms_device_t *device) {
    output_t *output = &device->compositor->output;
    output->refresh_millihertz = (int32_t)(device->pipe.mode.vrefresh * MILLIHERTZ_PER_HERTZ);
}

int kms_output_initialize(compositor_t *compositor, int accept_firmware) {
    kms_device_t *device = &kms_device;
    device->compositor = compositor;
    if (device_open(device, accept_firmware) < 0) return -1;
    if (device_events_initialize(device) < 0) {
        kms_buffers_destroy(device);
        close(device->card);
        return -1;
    }
    cursor_initialize(device);
    device->connected = 1;
    compositor->output.width = device->pipe.mode.hdisplay;
    compositor->output.height = device->pipe.mode.vdisplay;
    kms_backend.name = device->output_name;
    compositor->output.backend = &kms_backend;
    kms_output_mode_apply(device);
    fprintf(stderr, "[wayland] KMS: %s, %s\n", device->atomic ? "atomic commits" : "legacy page flips",
            !device->cursor.supported ? "no hardware cursor" : device->cursor.legacy ? "legacy hardware cursor" : "hardware cursor plane");
    device->modeset_needed = device->cursor_dirty = device->cursor.image_dirty = 1;
    return 0;
}
