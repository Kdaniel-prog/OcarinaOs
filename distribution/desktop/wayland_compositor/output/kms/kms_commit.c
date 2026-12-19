/* distribution/desktop/wayland_compositor/output/kms/kms_commit.c — frames and the cursor reach the screen: atomic commits, or legacy page flips and cursor ioctls. */
#include "kms.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define COMMIT_OBJECT_LIMIT   4     /* connector, CRTC, primary plane, cursor plane */
#define COMMIT_PROPERTY_LIMIT 32    /* 1 + 2 + 10 + 12 at most */
#define FIXED_POINT_SHIFT     16    /* plane source coordinates are 16.16 fixed point */

typedef struct {
    uint32_t objects[COMMIT_OBJECT_LIMIT], counts[COMMIT_OBJECT_LIMIT];
    uint32_t properties[COMMIT_PROPERTY_LIMIT];
    uint64_t values[COMMIT_PROPERTY_LIMIT];
    uint32_t object_count, property_count;
} atomic_request_t;

typedef struct {
    uint32_t framebuffer_id, width, height;
    int32_t  x, y, hotspot_x, hotspot_y;
} plane_geometry_t;

/* Properties of one object go in one run; a property the driver lacks (id 0) is left out. */
static void request_add(atomic_request_t *request, uint32_t object, uint32_t property, uint64_t value) {
    if (!property) return;
    if (!request->object_count || request->objects[request->object_count - 1] != object) {
        request->objects[request->object_count] = object;
        request->counts[request->object_count++] = 0;
    }
    request->counts[request->object_count - 1]++;
    request->properties[request->property_count] = property;
    request->values[request->property_count++] = value;
}

static void request_add_plane(atomic_request_t *request, const kms_plane_t *plane, uint32_t crtc_id, const plane_geometry_t *geometry) {
    const kms_plane_properties_t *properties = &plane->properties;
    request_add(request, plane->id, properties->framebuffer, geometry->framebuffer_id);
    request_add(request, plane->id, properties->crtc, geometry->framebuffer_id ? crtc_id : 0);
    if (!geometry->framebuffer_id) return;
    request_add(request, plane->id, properties->source_x, 0);
    request_add(request, plane->id, properties->source_y, 0);
    request_add(request, plane->id, properties->source_width, (uint64_t)geometry->width << FIXED_POINT_SHIFT);
    request_add(request, plane->id, properties->source_height, (uint64_t)geometry->height << FIXED_POINT_SHIFT);
    request_add(request, plane->id, properties->crtc_x, (uint64_t)(int64_t)geometry->x);
    request_add(request, plane->id, properties->crtc_y, (uint64_t)(int64_t)geometry->y);
    request_add(request, plane->id, properties->crtc_width, geometry->width);
    request_add(request, plane->id, properties->crtc_height, geometry->height);
    request_add(request, plane->id, properties->hotspot_x, (uint64_t)(int64_t)geometry->hotspot_x);
    request_add(request, plane->id, properties->hotspot_y, (uint64_t)(int64_t)geometry->hotspot_y);
}

static int64_t mode_blob_create(kms_device_t *device) {
    if (device->mode_blob) return 0;
    struct drm_mode_create_blob blob = { .data = (uintptr_t)&device->pipe.mode, .length = sizeof(device->pipe.mode) };
    int64_t result = kms_ioctl(device->card, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob);
    if (result == 0) device->mode_blob = blob.blob_id;
    return result;
}

static void request_add_modeset(atomic_request_t *request, const kms_device_t *device) {
    const kms_pipe_t *pipe = &device->pipe;
    request_add(request, pipe->connector_id, pipe->connector_crtc_property, pipe->crtc_id);
    request_add(request, pipe->crtc_id, pipe->crtc_mode_property, device->mode_blob);
    request_add(request, pipe->crtc_id, pipe->crtc_active_property, 1);
}

/* The image goes into the buffer the plane does not show; the new framebuffer id makes the driver take it. */
static void cursor_image_draw(kms_device_t *device) {
    kms_cursor_t *cursor = &device->cursor;
    kms_buffer_t *buffer = &cursor->buffers[!cursor->shown];
    memset(buffer->pixels, 0, (size_t)buffer->pitch * buffer->height);
    seat_cursor_paint(device->compositor, buffer->image, 0, 0);
    cursor->shown = !cursor->shown;
    cursor->image_dirty = 0;
}

static void request_add_cursor(atomic_request_t *request, kms_device_t *device) {
    kms_cursor_t *cursor = &device->cursor;
    plane_geometry_t geometry = { 0 };
    if (cursor->visible) {
        if (cursor->image_dirty) cursor_image_draw(device);
        const kms_buffer_t *buffer = &cursor->buffers[cursor->shown];
        geometry = (plane_geometry_t){ buffer->framebuffer_id, buffer->width, buffer->height, cursor->x, cursor->y,
                                       cursor->hotspot_x, cursor->hotspot_y };
    }
    request_add_plane(request, &device->pipe.cursor, device->pipe.crtc_id, &geometry);
}

static int64_t atomic_commit(kms_device_t *device, int frame, int cursor) {
    atomic_request_t request = { 0 };
    uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
    if (frame && device->modeset_needed) {
        int64_t result = mode_blob_create(device);
        if (result) return result;
        request_add_modeset(&request, device);
        flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
    }
    if (frame) {
        const kms_buffer_t *back = &device->buffers[!device->front];
        plane_geometry_t geometry = { back->framebuffer_id, back->width, back->height, 0, 0, 0, 0 };
        request_add_plane(&request, &device->pipe.primary, device->pipe.crtc_id, &geometry);
    }
    if (cursor) request_add_cursor(&request, device);
    struct drm_mode_atomic commit = {
        .flags = flags, .count_objs = request.object_count, .objs_ptr = (uintptr_t)request.objects,
        .count_props_ptr = (uintptr_t)request.counts, .props_ptr = (uintptr_t)request.properties,
        .prop_values_ptr = (uintptr_t)request.values,
    };
    return kms_ioctl(device->card, DRM_IOCTL_MODE_ATOMIC, &commit);
}

/* MODE_CURSOR2 copies the image at once; it waits until the mode is set. */
static int64_t legacy_cursor_apply(kms_device_t *device) {
    kms_cursor_t *cursor = &device->cursor;
    if (device->modeset_needed) return 0;
    uint32_t flags = DRM_MODE_CURSOR_MOVE | (cursor->image_dirty ? DRM_MODE_CURSOR_BO : 0);
    if (cursor->image_dirty && cursor->visible) cursor_image_draw(device);
    cursor->image_dirty = 0;
    const kms_buffer_t *buffer = &cursor->buffers[cursor->shown];
    struct drm_mode_cursor2 request = {
        .flags = flags, .crtc_id = device->pipe.crtc_id, .x = cursor->x, .y = cursor->y,
        .width = buffer->width, .height = buffer->height, .handle = cursor->visible ? buffer->handle : 0,
        .hot_x = cursor->hotspot_x, .hot_y = cursor->hotspot_y,
    };
    device->cursor_dirty = 0;
    return kms_ioctl(device->card, DRM_IOCTL_MODE_CURSOR2, &request);
}

/* A driver without a legacy cursor refuses it: the frame draws the pointer from then on. */
static void legacy_cursor_result(kms_device_t *device, int64_t result) {
    if (result == -EACCES) { kms_master_lost(device); return; }
    if (result == 0 || !device->cursor.supported) return;
    device->cursor.supported = 0;
    output_cursor_update(device->compositor, 1);
}

/* SETCRTC sets the mode and shows the frame at once (no event); later frames flip on vblank. */
static int64_t legacy_commit(kms_device_t *device) {
    kms_pipe_t *pipe = &device->pipe;
    uint32_t framebuffer_id = device->buffers[!device->front].framebuffer_id;
    if (!device->modeset_needed) {
        struct drm_mode_crtc_page_flip flip = { .crtc_id = pipe->crtc_id, .fb_id = framebuffer_id, .flags = DRM_MODE_PAGE_FLIP_EVENT };
        return kms_ioctl(device->card, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
    }
    struct drm_mode_crtc crtc = {
        .set_connectors_ptr = (uintptr_t)&pipe->connector_id, .count_connectors = 1, .crtc_id = pipe->crtc_id,
        .fb_id = framebuffer_id, .mode_valid = 1, .mode = pipe->mode,
    };
    int64_t result = kms_ioctl(device->card, DRM_IOCTL_MODE_SETCRTC, &crtc);
    if (result) return result;
    device->modeset_needed = 0;
    device->front = !device->front;
    device->frame_waiting = 0;
    device->cursor.image_dirty = 1;
    output_presented_after_refresh(device->compositor);
    legacy_cursor_result(device, legacy_cursor_apply(device));
    return 1;
}

/* A driver that refuses the cursor plane or the atomic modeset still gets a desktop: software cursor, then legacy KMS. */
static int commit_fallback(kms_device_t *device, int frame, int cursor) {
    if (cursor) {
        device->cursor.supported = 0;
        output_cursor_update(device->compositor, 1);
    }
    if (!frame || !device->modeset_needed || !device->atomic) return 0;
    device->atomic = 0;
    device->cursor.legacy = 1;
    fprintf(stderr, "[wayland] KMS: atomic modeset refused, legacy page flips from now on\n");
    return 1;
}

static void commit_failed(kms_device_t *device, int frame, int cursor, int64_t result) {
    static int reported;
    if (result == -EACCES) kms_master_lost(device);
    else if (!reported++) fprintf(stderr, "[wayland] KMS: commit failed: %s\n", strerror((int)-result));
    if (result != -EACCES && commit_fallback(device, frame, cursor)) { kms_commit_next(device); return; }
    if (!frame) return;
    device->frame_waiting = 0;
    output_presented_after_refresh(device->compositor);
}

void kms_commit_next(kms_device_t *device) {
    if (device->commit_in_flight || !device->master || !device->connected) return;
    int frame = device->frame_waiting, cursor = device->cursor_dirty && device->cursor.supported && !device->cursor.legacy;
    if ((!frame && !cursor) || (device->modeset_needed && !frame)) return;   /* the mode is set together with the first frame */
    int64_t result = device->atomic ? atomic_commit(device, frame, cursor) : legacy_commit(device);
    if (result < 0) { commit_failed(device, frame, cursor, result); return; }
    if (result > 0) return;   /* the legacy modeset is already on the screen */
    device->commit_in_flight = 1;
    device->frame_in_flight = frame;
    if (frame) { device->frame_waiting = 0; device->modeset_needed = 0; }
    if (cursor) device->cursor_dirty = 0;
}

void kms_flip_completed(kms_device_t *device) {
    if (!device->commit_in_flight) return;
    device->commit_in_flight = 0;
    if (device->frame_in_flight) {
        device->frame_in_flight = 0;
        device->front = !device->front;
        output_presented(device->compositor);
    }
    kms_commit_next(device);
}

/* The damage goes into the back buffer together with what changed while that buffer was on the screen. */
void kms_present(compositor_t *compositor, pixman_region32_t *damage) {
    kms_device_t *device = &kms_device;
    for (int index = 0; index < KMS_BUFFER_COUNT; index++)
        pixman_region32_union(&device->buffers[index].stale, &device->buffers[index].stale, damage);
    if (!device->master || !device->connected) { output_presented_after_refresh(compositor); return; }
    kms_buffer_t *back = &device->buffers[!device->front];
    output_copy_to(compositor, back->image, &back->stale);
    pixman_region32_clear(&back->stale);
    device->frame_waiting = 1;
    kms_commit_next(device);
}

/* A pointer image larger than the cursor plane is drawn into the frame instead. */
int kms_cursor_update(compositor_t *compositor, int image_changed) {
    kms_device_t *device = &kms_device;
    kms_cursor_t *cursor = &device->cursor;
    if (!cursor->supported) return 0;
    box_t box = seat_cursor_box(compositor);
    int fits = box.width <= (int32_t)cursor->buffers[0].width && box.height <= (int32_t)cursor->buffers[0].height;
    int visible = fits && !compositor->seat.cursor_hidden && box.width > 0 && box.height > 0;
    if (visible != cursor->visible || (image_changed && visible)) cursor->image_dirty = 1;
    cursor->visible = visible;
    cursor->x = box.x;
    cursor->y = box.y;
    cursor->hotspot_x = compositor->seat.cursor_hotspot_x;
    cursor->hotspot_y = compositor->seat.cursor_hotspot_y;
    device->cursor_dirty = 1;
    if (!cursor->legacy) kms_commit_next(device);
    else if (device->master && device->connected) legacy_cursor_result(device, legacy_cursor_apply(device));
    return cursor->supported && fits;
}
