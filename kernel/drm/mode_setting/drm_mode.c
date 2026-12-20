/* kernel/drm/mode_setting/drm_mode.c — KMS: CRTCs, connectors, planes, display events and framebuffers. See docs/drivers/graphics.md */
#include "drm/drm_private.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "mm/virtual/user_memory.h"
#include "core/kernel_services.h"
#include "hal/platform/time/system_timer.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include "sched/timer.h"

#define DRM_CRTC_ID               1
#define DRM_ENCODER_ID            2
#define DRM_CONNECTOR_ID          3
#define DRM_CONNECTOR_TYPE_ID     1
#define DRM_CONNECTOR_COUNT       1
#define DRM_PLANE_ID              4
#define DRM_FIRST_MODE_ID         5
#define DRM_OVERLAY_ID            7
#define DRM_CURSOR_PLANE_ID       8
#define DRM_FIRST_FRAMEBUFFER_ID  16
#define FRAMEBUFFER_ID_BATCH      32      /* framebuffer ids GETRESOURCES reads per mode_lock hold */
#define DRM_MODE_MAX              2
#define DRM_CRTC_MASK             1
#define DRM_ENCODER_MASK          1
#define DRM_KEEP_CURRENT_FRAMEBUFFER 0xFFFFFFFFu
#define BITS_PER_PIXEL            32
#define LEGACY_DEPTH_XRGB         24
#define LEGACY_DEPTH_ARGB         32

/* Synthetic reduced-blanking timings for the virtual display. */
#define MODE_REFRESH_HERTZ         60
#define MODE_HORIZONTAL_SYNC_START 48
#define MODE_HORIZONTAL_SYNC_END   80
#define MODE_HORIZONTAL_BLANKING   160
#define MODE_VERTICAL_SYNC_START   3
#define MODE_VERTICAL_SYNC_END     8
#define MODE_VERTICAL_BLANKING     23
#define HERTZ_PER_KILOHERTZ        1000
#define NANOSECONDS_PER_KILOHERTZ_CYCLE 1000000ULL
#define VBLANK_WAIT_LIMIT_NANOSECONDS (3 * NANOSECONDS_PER_SECOND)   /* Linux drm_wait_vblank_ioctl waits 3 s */
#define CURSOR_PITCH               (DRM_CURSOR_SIZE * DRM_BYTES_PER_PIXEL)
#define FIXED_ONE                  65536U   /* 16.16 fixed point, plane source coordinates */

/* Framebuffer id -> drm_framebuffer_t; the boot framebuffer gets the first id and is never removed. */
static id_table_t framebuffers = ID_TABLE_INITIALIZER(DRM_FIRST_FRAMEBUFFER_ID);
static drm_framebuffer_t firmware_framebuffer;
/* KMS state (crtc, framebuffers) changes under this lock: flushes and scanout changes sleep (Linux modeset locks). */
static sleep_lock_t mode_lock = SLEEP_LOCK_INITIALIZER;

static uint32_t firmware_mode_index;
static uint32_t width_millimeters, height_millimeters;
#define OUTPUT_LIMIT 16
#define OUTPUT_STRIDE 0x01000000U
static unsigned output_count = 1;
static uint32_t output_id(unsigned output, uint32_t id) { return output * OUTPUT_STRIDE + id; }
static unsigned output_index(uint32_t id) { return id / OUTPUT_STRIDE; }
static int valid_id(uint32_t id, uint32_t base) {
    return output_index(id) < output_count && id % OUTPUT_STRIDE == base;
}
static void display_worker(void);
static int worker_started;
static void cancel_vblank(drm_file_t *file);
static int worker_start(void);
static int commit_pending(unsigned output);
static void pending_forget(unsigned output, uint32_t framebuffer_id);
static int cursor_plane_visible(const drm_file_t *file);
static timer_event_t frame_timer;
static void frame_timer_expired(timer_event_t *timer);

/* Advertised modes have permanent blob IDs. User blobs have a separate, bounded lifetime. */
#define MODE_BLOB_LIMIT 64
#define FIRST_USER_BLOB 0x80000000U
typedef struct {
    drm_file_t *owner;
    struct drm_mode_modeinfo mode;
} mode_blob_t;
static mode_blob_t mode_blobs[MODE_BLOB_LIMIT];
static const uint32_t formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };

static int64_t object_properties(drm_file_t *file, struct drm_mode_obj_get_properties *request);

static struct {
    int enabled;
    uint32_t framebuffer_id;
    uint32_t x, y;
    struct drm_mode_modeinfo mode;
    struct drm_mode_modeinfo modes[DRM_MODE_MAX];
    uint32_t mode_count;
    struct drm_mode_set_plane overlay;
    drm_framebuffer_t shadow;
    drm_file_t *cursor_owner;          /* legacy cursor ioctl: hidden when this file closes */
    struct drm_mode_cursor2 cursor;
    uint32_t cursor_framebuffer_id;    /* cursor plane: the framebuffer it shows, 0 = legacy image or hidden */
} heads[OUTPUT_LIMIT];

/* ── Modes ──────────────────────────────────────────────────────────────── */

static char *decimal_append(char *output, uint32_t value) {
    char digits[10];
    int count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (count) *output++ = digits[--count];
    return output;
}

static void mode_build(struct drm_mode_modeinfo *mode, uint32_t width, uint32_t height, int preferred) {
    drm_zero(mode, sizeof(*mode));
    mode->hdisplay = (uint16_t)width;
    mode->hsync_start = (uint16_t)(width + MODE_HORIZONTAL_SYNC_START);
    mode->hsync_end = (uint16_t)(width + MODE_HORIZONTAL_SYNC_END);
    mode->htotal = (uint16_t)(width + MODE_HORIZONTAL_BLANKING);
    mode->vdisplay = (uint16_t)height;
    mode->vsync_start = (uint16_t)(height + MODE_VERTICAL_SYNC_START);
    mode->vsync_end = (uint16_t)(height + MODE_VERTICAL_SYNC_END);
    mode->vtotal = (uint16_t)(height + MODE_VERTICAL_BLANKING);
    mode->vrefresh = MODE_REFRESH_HERTZ;
    mode->clock = (uint32_t)((uint64_t)mode->htotal * mode->vtotal * MODE_REFRESH_HERTZ / HERTZ_PER_KILOHERTZ);
    mode->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC;
    mode->type = DRM_MODE_TYPE_DRIVER | (preferred ? DRM_MODE_TYPE_PREFERRED : 0);
    char *name = decimal_append(mode->name, width);
    *name++ = 'x';
    *decimal_append(name, height) = '\0';
}

/* ── Framebuffers and scanout ───────────────────────────────────────────── */

static drm_framebuffer_t *framebuffer_find(uint32_t id) { return id_table_find(&framebuffers, id); }

static int64_t framebuffer_flush(const drm_framebuffer_t *framebuffer, const drm_rectangle_t *rectangle) {
    return drm_device.driver->framebuffer_flush(framebuffer, rectangle) ? 0 : -EIO;
}

static int program_output(unsigned output, uint32_t resource, const drm_rectangle_t *area) {
    if (drm_device.driver->output_set) return drm_device.driver->output_set(output, resource, area);
    return !output && drm_device.driver->scanout_set(resource, area);
}

/* A separately charged XRGB shadow keeps guest-owned primary and overlay pixels intact. */
typedef struct {
    const drm_framebuffer_t *source;
    drm_rectangle_t area;               /* in the source */
    uint32_t destination_x, destination_y;
} pixel_copy_t;

static int pixels_copy(drm_framebuffer_t *dst, const pixel_copy_t *copy) {
    const drm_framebuffer_t *src = copy->source;
    uint32_t sx = copy->area.x, sy = copy->area.y, width = copy->area.width, height = copy->area.height;
    uint32_t dx = copy->destination_x, dy = copy->destination_y;
    if (!src || !src->object || src->host_owns_contents || !dst->object ||
        (uint64_t)sx + width > src->width || (uint64_t)sy + height > src->height ||
        (uint64_t)dx + width > dst->width || (uint64_t)dy + height > dst->height) return 0;
    for (unsigned row = 0; row < height; row++) {
        uint64_t from = (uint64_t)(sy + row) * src->pitch + sx * 4ULL;
        uint64_t to = (uint64_t)(dy + row) * dst->pitch + dx * 4ULL;
        uint64_t remaining = width * 4ULL;
        while (remaining) {
            const page_run_t *a = page_runs_find(&src->object->guest_memory, from / DRM_PAGE_SIZE);
            const page_run_t *b = page_runs_find(&dst->object->guest_memory, to / DRM_PAGE_SIZE);
            if (!a || !b) return 0;
            uint64_t in = from - a->first_page * DRM_PAGE_SIZE, out = to - b->first_page * DRM_PAGE_SIZE;
            uint64_t length = a->page_count * DRM_PAGE_SIZE - in;
            if (length > b->page_count * DRM_PAGE_SIZE - out) length = b->page_count * DRM_PAGE_SIZE - out;
            if (length > remaining) length = remaining;
            drm_copy(phys_to_virt(b->physical_address + out), phys_to_virt(a->physical_address + in), length);
            remaining -= length;
            from += length;
            to += length;
        }
    }
    return 1;
}

static int64_t compose(unsigned output, const drm_framebuffer_t *base, uint32_t x, uint32_t y) {
    drm_framebuffer_t *shadow = &heads[output].shadow;
    struct drm_mode_set_plane *p = &heads[output].overlay;
    pixel_copy_t primary = { base, { x, y, shadow->width, shadow->height }, 0, 0 };
    pixel_copy_t overlay = { framebuffer_find(p->fb_id), { p->src_x >> 16, p->src_y >> 16, p->crtc_w, p->crtc_h },
                             (uint32_t)p->crtc_x, (uint32_t)p->crtc_y };
    if (!pixels_copy(shadow, &primary) || !pixels_copy(shadow, &overlay)) return -EINVAL;
    drm_rectangle_t area = {0, 0, shadow->width, shadow->height};
    if (!program_output(output, shadow->resource_id, &area)) return -EIO;
    return framebuffer_flush(shadow, &area);
}

static void framebuffer_reference(drm_framebuffer_t *framebuffer) { framebuffer->reference_count++; }

/* Like Linux drm_framebuffer_put: the ID stays valid until the last plane or queued commit lets go of it. */
static void framebuffer_release(drm_framebuffer_t *framebuffer) {
    if (--framebuffer->reference_count) return;
    id_table_remove(&framebuffers, framebuffer->id);
    gem_object_release(framebuffer->object);
    kfree(framebuffer);
}

/* Points a plane at another framebuffer (0 = none): the new one is referenced before the old one goes. */
static void plane_framebuffer_set(uint32_t *plane, uint32_t id) {
    drm_framebuffer_t *next = id ? framebuffer_find(id) : NULL;
    drm_framebuffer_t *previous = *plane ? framebuffer_find(*plane) : NULL;
    if (next) framebuffer_reference(next);
    *plane = next ? id : 0;
    if (previous) framebuffer_release(previous);
}

static void overlay_release(unsigned output) {
    gem_object_t *object = heads[output].shadow.object;
    plane_framebuffer_set(&heads[output].overlay.fb_id, 0);
    heads[output].shadow = (drm_framebuffer_t){0};
    heads[output].overlay = (struct drm_mode_set_plane){0};
    if (object) gem_object_release(object);
}

/* Shows the primary plane alone again; the overlay goes even if the device refuses the switch. */
static void overlay_disable(unsigned output) {
    if (!heads[output].shadow.object) return;
    drm_framebuffer_t *base = heads[output].enabled ? framebuffer_find(heads[output].framebuffer_id) : NULL;
    drm_rectangle_t area = {heads[output].x, heads[output].y, heads[output].mode.hdisplay, heads[output].mode.vdisplay};
    int shown = base && program_output(output, base->resource_id, &area);
    overlay_release(output);
    if (shown) framebuffer_flush(base, &area);
}

/* The overlay is an unscaled XRGB8888 rectangle copied over a guest-backed primary framebuffer. */
static int64_t overlay_check(const struct drm_mode_set_plane *p, const drm_framebuffer_t *base,
                             const struct drm_mode_modeinfo *mode) {
    drm_framebuffer_t *source = framebuffer_find(p->fb_id);
    if (!source || !base) return -ENOENT;
    unsigned width = mode->hdisplay, height = mode->vdisplay;
    if (source->pixel_format != DRM_FORMAT_XRGB8888 || !source->object || source->host_owns_contents ||
        !base->object || base->host_owns_contents || !p->crtc_w || !p->crtc_h ||
        p->crtc_x < 0 || p->crtc_y < 0 || (uint64_t)p->crtc_x + p->crtc_w > width ||
        (uint64_t)p->crtc_y + p->crtc_h > height || ((p->src_x | p->src_y) & (FIXED_ONE - 1)) ||
        p->src_w != p->crtc_w * FIXED_ONE || p->src_h != p->crtc_h * FIXED_ONE ||
        (p->src_x >> 16) + p->crtc_w > source->width || (p->src_y >> 16) + p->crtc_h > source->height)
        return -EINVAL;
    return 0;
}

/* The shadow is charged to the client that first shows an overlay on the output. */
static int64_t shadow_allocate(unsigned output, drm_file_t *file) {
    drm_framebuffer_t *shadow = &heads[output].shadow;
    if (shadow->object) return 0;
    unsigned width = heads[output].mode.hdisplay, height = heads[output].mode.vdisplay;
    gem_object_t *object;
    int64_t error = gem_object_create(file, (uint64_t)width * height * DRM_BYTES_PER_PIXEL, 1, &object);
    if (error) return error;
    object->pitch = width * DRM_BYTES_PER_PIXEL;
    if (!drm_device.driver->display_only) {
        object->host_resource_created = drm_device.driver->dumb_create(object, width, height);
        if (!object->host_resource_created || !drm_device.driver->object_backing_attach(object)) {
            gem_object_release(object);
            return -EIO;
        }
    }
    *shadow = (drm_framebuffer_t){ .object = object, .owner = file, .width = width, .height = height,
        .pitch = object->pitch, .resource_id = object->resource_id, .pixel_format = DRM_FORMAT_XRGB8888 };
    return 0;
}

static void overlay_plane_store(unsigned output, const struct drm_mode_set_plane *plane) {
    uint32_t shown = heads[output].overlay.fb_id;
    heads[output].overlay = *plane;
    heads[output].overlay.fb_id = shown;
    plane_framebuffer_set(&heads[output].overlay.fb_id, plane->fb_id);
}

/* Called after overlay_check; a failed composition puts the previous overlay back. */
static int64_t overlay_apply(unsigned output, drm_file_t *file, const struct drm_mode_set_plane *plane) {
    drm_framebuffer_t *base = framebuffer_find(heads[output].framebuffer_id);
    if (!base || !heads[output].enabled) return -ENOENT;
    int64_t result = shadow_allocate(output, file);
    if (result) return result;
    struct drm_mode_set_plane previous = heads[output].overlay;
    overlay_plane_store(output, plane);
    result = compose(output, base, heads[output].x, heads[output].y);
    if (!result) return 0;
    overlay_plane_store(output, &previous);
    if (heads[output].overlay.fb_id) compose(output, base, heads[output].x, heads[output].y);
    else overlay_disable(output);
    return result;
}

/* Where a CRTC scans out: the framebuffer offset and the mode. */
typedef struct {
    uint32_t x, y;
    const struct drm_mode_modeinfo *mode;
} scanout_view_t;

static int64_t scanout_set(unsigned output, const drm_framebuffer_t *framebuffer, const scanout_view_t *view) {
    uint32_t x = view->x, y = view->y;
    const struct drm_mode_modeinfo *mode = view->mode;
    drm_rectangle_t visible = { x, y, mode->hdisplay, mode->vdisplay };
    int64_t result;
    if (heads[output].shadow.object) {
        if (mode->hdisplay != heads[output].shadow.width || mode->vdisplay != heads[output].shadow.height)
            return -EBUSY;
        result = compose(output, framebuffer, x, y);
        if (result) return result;
    } else {
        if (!program_output(output, framebuffer->resource_id, &visible)) return -EIO;
        result = framebuffer_flush(framebuffer, &visible);
    }
    if (result) {
        drm_framebuffer_t *previous = heads[output].enabled ? framebuffer_find(heads[output].framebuffer_id) : NULL;
        drm_rectangle_t old = { heads[output].x, heads[output].y, heads[output].mode.hdisplay, heads[output].mode.vdisplay };
        if (previous && program_output(output, previous->resource_id, &old))
            framebuffer_flush(previous, &old);
        if (!previous) program_output(output, 0, &(drm_rectangle_t){0});
        return result;
    }
    heads[output].enabled = 1;
    plane_framebuffer_set(&heads[output].framebuffer_id, framebuffer->id);
    heads[output].x = x;
    heads[output].y = y;
    if (&heads[output].mode != mode) drm_copy(&heads[output].mode, mode, sizeof(*mode));
    return 0;
}

static void scanout_forget(unsigned output) {
    overlay_release(output);
    heads[output].enabled = 0;
    plane_framebuffer_set(&heads[output].framebuffer_id, 0);
}

static int64_t scanout_disable(unsigned output) {
    drm_rectangle_t none = { 0, 0, 0, 0 };
    if (!program_output(output, 0, &none)) return -EIO;
    scanout_forget(output);
    return 0;
}

static int viewport_fits(const drm_framebuffer_t *framebuffer, uint32_t x, uint32_t y, const struct drm_mode_modeinfo *mode) {
    return (uint64_t)x + mode->hdisplay <= framebuffer->width && (uint64_t)y + mode->vdisplay <= framebuffer->height;
}

static void cursor_hide(unsigned output) {
    struct drm_mode_cursor2 hide = { .flags = DRM_MODE_CURSOR_BO };
    drm_device.driver->cursor(output, NULL, &hide);
    heads[output].cursor_owner = NULL;
    plane_framebuffer_set(&heads[output].cursor_framebuffer_id, 0);
}

/* Called with mode_lock held. Like Linux RMFB, the planes and queued commits that show it let go first. */
static void framebuffer_remove(drm_framebuffer_t *framebuffer) {
    uint32_t id = framebuffer->id;
    framebuffer_reference(framebuffer);
    for (unsigned output = 0; output < output_count; output++) {
        pending_forget(output, id);
        if (heads[output].overlay.fb_id == id) overlay_disable(output);
        if (heads[output].cursor_framebuffer_id == id) cursor_hide(output);
        if (heads[output].enabled && heads[output].framebuffer_id == id && scanout_disable(output))
            scanout_forget(output);   /* the framebuffer goes even if the device refused */
    }
    framebuffer->owner = NULL;
    framebuffer_release(framebuffer);   /* the owner's reference */
    framebuffer_release(framebuffer);
}

/* Like Linux CLOSEFB: the ID is given up, but planes keep showing the framebuffer until they switch away. */
int64_t drm_mode_closefb(drm_file_t *file, void *data) {
    struct drm_mode_closefb *request = data;
    if (request->pad) return -EINVAL;
    sleep_lock_acquire(&mode_lock);
    drm_framebuffer_t *framebuffer = framebuffer_find(request->fb_id);
    int64_t result = framebuffer && framebuffer->owner == file ? 0 : -ENOENT;
    if (!result) {
        framebuffer->owner = NULL;
        framebuffer_release(framebuffer);
    }
    sleep_lock_release(&mode_lock);
    return result;
}

/* Like Linux fbdev restore on last close: the boot framebuffer comes back. */
void drm_mode_file_release(drm_file_t *file) {
    unsigned output = 0;
    sleep_lock_acquire(&mode_lock);
    cancel_vblank(file);
    for (unsigned i = 0; i < output_count; i++) {
        if (heads[i].shadow.owner == file) overlay_disable(i);
        if (heads[i].cursor_owner == file) cursor_hide(i);
    }
    for (unsigned i = 0; i < MODE_BLOB_LIMIT; i++)
        if (mode_blobs[i].owner == file) mode_blobs[i].owner = NULL;
    uint32_t id = DRM_FIRST_FRAMEBUFFER_ID;
    drm_framebuffer_t *framebuffer;
    while ((framebuffer = id_table_next(&framebuffers, &id))) {
        if (framebuffer->owner == file) framebuffer_remove(framebuffer);
        id++;
    }
    if (!file->render_node && file->was_master && !drm_master() && !heads[output].enabled &&
        heads[output].mode_count && !commit_pending(output))
        scanout_set(output, &firmware_framebuffer, &(scanout_view_t){ 0, 0, &heads[output].modes[firmware_mode_index] });
    sleep_lock_release(&mode_lock);
}

void drm_mode_initialize(void) {
    unsigned output = 0;
    timer_event_initialize(&frame_timer, frame_timer_expired);
    drm_display_t display;
    drm_device.driver->display(&display);
    width_millimeters = display.width_millimeters;
    height_millimeters = display.height_millimeters;
    uint32_t firmware_width = (uint32_t)fb_get_width();
    uint32_t firmware_height = (uint32_t)fb_get_height();
    mode_build(&heads[output].modes[heads[output].mode_count++], display.width, display.height, 1);
    if (display.width != firmware_width || display.height != firmware_height) {
        firmware_mode_index = heads[output].mode_count;
        mode_build(&heads[output].modes[heads[output].mode_count++], firmware_width, firmware_height, 0);
    }
    drm_framebuffer_t *firmware = &firmware_framebuffer;
    if (!id_table_allocate(&framebuffers, firmware, &firmware->id)) return;
    firmware->reference_count = 1;   /* never released: the boot framebuffer lives as long as the device */
    firmware->resource_id = drm_device.driver->firmware_resource_id;
    firmware->width = firmware_width;
    firmware->height = firmware_height;
    firmware->pitch = (uint32_t)fb_get_pitch();
    firmware->pixel_format = DRM_FORMAT_XRGB8888;
    heads[output].enabled = 1;
    plane_framebuffer_set(&heads[output].framebuffer_id, firmware->id);
    drm_copy(&heads[output].mode, &heads[output].modes[firmware_mode_index], sizeof(heads[output].mode));
    if (drm_device.driver->outputs) {
        drm_display_t displays[OUTPUT_LIMIT];
        unsigned count = drm_device.driver->outputs(displays, 0);
        if (count && count <= OUTPUT_LIMIT) output_count = count;
        for (unsigned i = 1; i < count && i < OUTPUT_LIMIT; i++) {
            if (!displays[i].width || !displays[i].height) continue;
            mode_build(&heads[i].modes[0], displays[i].width, displays[i].height, 1);
            heads[i].mode_count = 1;
        }
    }
}

/* ── Resource queries ───────────────────────────────────────────────────── */

/* Stores id at array[index] if the caller's array has room, as Linux put_user loops do. */
static int id_store(uint64_t array, uint32_t capacity, uint32_t index, uint32_t id) {
    if (index >= capacity) return 0;
    return put_user(id, array + (uint64_t)index * sizeof(uint32_t));
}

/* Up to FRAMEBUFFER_ID_BATCH of the caller's framebuffer ids from *id on, read under mode_lock. */
static uint32_t framebuffer_ids_collect(const drm_file_t *file, uint32_t *id, uint32_t *batch) {
    uint32_t count = 0;
    drm_framebuffer_t *framebuffer;
    sleep_lock_acquire(&mode_lock);
    for (; count < FRAMEBUFFER_ID_BATCH && (framebuffer = id_table_next(&framebuffers, id)); (*id)++)
        if (framebuffer->owner == file) batch[count++] = *id;
    sleep_lock_release(&mode_lock);
    return count;
}

/* Lists the caller's own framebuffers, like Linux (file_priv->fbs); ids are stored in batches, since a store can sleep. */
int64_t drm_mode_getresources(drm_file_t *file, void *data) {
    struct drm_mode_card_res *resources = data;
    uint32_t count = 0, id = DRM_FIRST_FRAMEBUFFER_ID, batch[FRAMEBUFFER_ID_BATCH], batch_count;
    do {
        batch_count = framebuffer_ids_collect(file, &id, batch);
        for (uint32_t index = 0; index < batch_count; index++)
            if (id_store(resources->fb_id_ptr, resources->count_fbs, count++, batch[index])) return -EFAULT;
    } while (batch_count == FRAMEBUFFER_ID_BATCH);
    resources->count_fbs = count;
    for (unsigned i = 0; i < output_count; i++) {
        if (id_store(resources->crtc_id_ptr, resources->count_crtcs, i, output_id(i, DRM_CRTC_ID)) ||
            id_store(resources->connector_id_ptr, resources->count_connectors, i, output_id(i, DRM_CONNECTOR_ID)) ||
            id_store(resources->encoder_id_ptr, resources->count_encoders, i, output_id(i, DRM_ENCODER_ID))) return -EFAULT;
    }
    resources->count_crtcs = resources->count_connectors = resources->count_encoders = output_count;
    resources->min_width = DRM_DIMENSION_MIN;
    resources->max_width = DRM_DIMENSION_MAX;
    resources->min_height = DRM_DIMENSION_MIN;
    resources->max_height = DRM_DIMENSION_MAX;
    return 0;
}

int64_t drm_mode_getconnector(drm_file_t *file, void *data) {
    struct drm_mode_get_connector *connector = data;
    if (!valid_id(connector->connector_id, DRM_CONNECTOR_ID)) return -ENOENT;
    unsigned output = output_index(connector->connector_id);
    struct drm_mode_modeinfo snapshot[DRM_MODE_MAX];
    sleep_lock_acquire(&mode_lock);
    if (drm_device.driver->outputs) worker_start();
    uint32_t count = heads[output].mode_count;
    drm_copy(snapshot, heads[output].modes, count * sizeof(*snapshot));
    connector->encoder_id = heads[output].enabled ? output_id(output, DRM_ENCODER_ID) : 0;
    sleep_lock_release(&mode_lock);
    if (count && connector->count_modes >= count) {
        if (copy_to_user(connector->modes_ptr, snapshot, count * sizeof(*snapshot)) < 0)
            return -EFAULT;
    }
    if (id_store(connector->encoders_ptr, connector->count_encoders, 0, output_id(output, DRM_ENCODER_ID))) return -EFAULT;
    connector->count_modes = count;
    struct drm_mode_obj_get_properties props = {
        connector->props_ptr, connector->prop_values_ptr, connector->count_props,
        connector->connector_id, DRM_MODE_OBJECT_CONNECTOR
    };
    int64_t result = object_properties(file, &props);
    if (result) return result;
    connector->count_props = props.count_props;
    connector->count_encoders = 1;
    connector->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    connector->connector_type_id = DRM_CONNECTOR_TYPE_ID + output;
    connector->connection = count ? DRM_MODE_CONNECTED : 2;
    connector->mm_width = output ? 0 : width_millimeters;
    connector->mm_height = output ? 0 : height_millimeters;
    connector->subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
    return 0;
}

int64_t drm_mode_getencoder(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_get_encoder *encoder = data;
    if (!valid_id(encoder->encoder_id, DRM_ENCODER_ID)) return -ENOENT;
    unsigned output = output_index(encoder->encoder_id);
    encoder->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
    sleep_lock_acquire(&mode_lock);
    encoder->crtc_id = heads[output].enabled ? output_id(output, DRM_CRTC_ID) : 0;
    sleep_lock_release(&mode_lock);
    encoder->possible_crtcs = DRM_CRTC_MASK << output;
    encoder->possible_clones = DRM_ENCODER_MASK << output;
    return 0;
}

int64_t drm_mode_getcrtc(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_crtc *request = data;
    if (!valid_id(request->crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(request->crtc_id);
    sleep_lock_acquire(&mode_lock);
    request->fb_id = heads[output].enabled ? heads[output].framebuffer_id : 0;
    request->x = heads[output].x;
    request->y = heads[output].y;
    request->gamma_size = 0;
    request->mode_valid = (uint32_t)heads[output].enabled;
    if (heads[output].enabled) drm_copy(&request->mode, &heads[output].mode, sizeof(request->mode));
    else drm_zero(&request->mode, sizeof(request->mode));
    sleep_lock_release(&mode_lock);
    return 0;
}

/* ── Mode setting ───────────────────────────────────────────────────────── */

/* Like Linux drm_mode_setcrtc: more connectors than the device has is EINVAL. */
static int64_t connectors_check(unsigned output, const struct drm_mode_crtc *request) {
    if (request->count_connectors == 0 || request->count_connectors > DRM_CONNECTOR_COUNT) return -EINVAL;
    for (uint32_t index = 0; index < request->count_connectors; index++) {
        uint32_t connector_id;
        if (get_user(connector_id, request->set_connectors_ptr + (uint64_t)index * sizeof(uint32_t)) < 0) return -EFAULT;
        if (connector_id != output_id(output, DRM_CONNECTOR_ID)) return -ENOENT;
    }
    return 0;
}

static int64_t crtc_set_locked(unsigned output, const struct drm_mode_crtc *request) {
    if (request->mode_valid && !heads[output].mode_count) return -EINVAL;
    if (!request->mode_valid) {
        if (request->fb_id || request->count_connectors) return -EINVAL;
        return scanout_disable(output);
    }
    uint32_t framebuffer_id = request->fb_id == DRM_KEEP_CURRENT_FRAMEBUFFER ? heads[output].framebuffer_id : request->fb_id;
    if (request->fb_id == DRM_KEEP_CURRENT_FRAMEBUFFER && !heads[output].enabled) return -EINVAL;
    drm_framebuffer_t *framebuffer = framebuffer_find(framebuffer_id);
    if (!framebuffer) return -ENOENT;
    const struct drm_mode_modeinfo *mode = &request->mode;
    if (!mode->hdisplay || !mode->vdisplay || mode->hdisplay > DRM_DIMENSION_MAX || mode->vdisplay > DRM_DIMENSION_MAX)
        return -EINVAL;
    if (!viewport_fits(framebuffer, request->x, request->y, mode)) return -ENOSPC;
    int64_t result = connectors_check(output, request);
    if (result) return result;
    return scanout_set(output, framebuffer, &(scanout_view_t){ request->x, request->y, mode });
}

int64_t drm_mode_setcrtc(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_crtc *request = data;
    if (!valid_id(request->crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(request->crtc_id);
    sleep_lock_acquire(&mode_lock);
    int64_t result = commit_pending(output) ? -EBUSY : crtc_set_locked(output, request);
    sleep_lock_release(&mode_lock);
    return result;
}

/* ── Display timing, nonblocking commits and vblank events ──────────────── */

/* What one commit changes on an output; it is validated before it is queued or applied. */
typedef enum { PRIMARY_KEEP, PRIMARY_SET, PRIMARY_DISABLE } primary_change_t;
typedef enum { OVERLAY_KEEP, OVERLAY_SET, OVERLAY_DISABLE } overlay_change_t;
typedef enum { CURSOR_KEEP, CURSOR_SET, CURSOR_MOVE, CURSOR_HIDE } cursor_change_t;
typedef struct {
    drm_file_t *submitter;           /* charged for an overlay shadow buffer */
    primary_change_t primary;
    uint32_t framebuffer_id, x, y;
    struct drm_mode_modeinfo mode;
    overlay_change_t overlay;
    struct drm_mode_set_plane overlay_plane;
    cursor_change_t cursor;
    uint32_t cursor_framebuffer_id;
    int32_t cursor_x, cursor_y, hotspot_x, hotspot_y;
} kms_plan_t;

typedef struct {
    unsigned output;
    drm_file_t *file;
    uint32_t flags;      /* DRM_MODE_ATOMIC_* and DRM_MODE_PAGE_FLIP_EVENT */
    uint64_t cookie;     /* user data of the completion event */
} commit_request_t;

/* One display worker, woken by the frame timer and by display-change interrupts (docs/drivers/graphics.md). */
#define DISPLAY_WORK_FRAME   1U
#define DISPLAY_WORK_OUTPUTS 2U
static wait_queue_t display_wait = WAIT_QUEUE_INITIALIZER;
static uint32_t display_work = DISPLAY_WORK_OUTPUTS;   /* the first pass catches changes reported before the worker ran */

/* Like Linux, each CRTC has at most one nonblocking commit in flight; it pins its submitter and framebuffers. */
typedef struct {
    drm_file_t *file;
    uint32_t target;     /* the frame it is applied in */
    kms_plan_t plan;
    int event;
    uint64_t cookie;
} pending_commit_t;
static pending_commit_t pending[OUTPUT_LIMIT];

#define VBLANK_SLOTS 32
static struct {
    drm_file_t *file;
    unsigned output;
    uint32_t target;
    uint64_t cookie;
} vblank_events[VBLANK_SLOTS];

/* Like Linux drm_calc_timestamping_constants: the frame period follows the pixel clock and the totals. */
static uint64_t frame_duration(unsigned output) {
    const struct drm_mode_modeinfo *mode = &heads[output].mode;
    uint32_t clock = __atomic_load_n(&mode->clock, __ATOMIC_RELAXED);   /* vblank waits read it without mode_lock */
    if (!clock || !mode->htotal || !mode->vtotal) return NANOSECONDS_PER_SECOND / MODE_REFRESH_HERTZ;
    return (uint64_t)mode->htotal * mode->vtotal * NANOSECONDS_PER_KILOHERTZ_CYCLE / clock;
}

static uint32_t frame_sequence(unsigned output) {
    return (uint32_t)(system_timer_nanoseconds() / frame_duration(output));
}

/* Monotonic start of a frame; sequences wrap at 32 bits like Linux vblank counters. */
static uint64_t frame_start(unsigned output, uint32_t sequence) {
    uint64_t duration = frame_duration(output);
    uint64_t current = system_timer_nanoseconds() / duration;
    int64_t frame = (int64_t)current + (int32_t)(sequence - (uint32_t)current);
    return frame > 0 ? (uint64_t)frame * duration : 0;
}

/* Events carry the start of the frame they complete in, like Linux vblank timestamps. */
static void vblank_event_send(unsigned output, drm_file_t *file, uint32_t type, uint64_t user_data) {
    uint32_t sequence = frame_sequence(output);
    uint64_t time = frame_start(output, sequence);
    struct drm_event_vblank event = {
        .base = { type, sizeof(struct drm_event_vblank) },
        .user_data = user_data,
        .tv_sec = (uint32_t)(time / NANOSECONDS_PER_SECOND),
        .tv_usec = (uint32_t)(time % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND),
        .sequence = sequence,
        .crtc_id = output_id(output, DRM_CRTC_ID),
    };
    drm_event_queue(file, &event);
}

static int commit_pending(unsigned output) { return pending[output].file != NULL; }

static int worker_start(void) {
    if (!worker_started) worker_started = kernel_thread_start(display_worker) != NULL;
    return worker_started;
}

static void display_work_signal(uint32_t work) {
    __atomic_or_fetch(&display_work, work, __ATOMIC_RELEASE);
    wait_queue_wake_all(&display_wait);
}

static void frame_timer_expired(timer_event_t *timer) {
    (void)timer;
    display_work_signal(DISPLAY_WORK_FRAME);
}

void drm_mode_outputs_changed(void) { display_work_signal(DISPLAY_WORK_OUTPUTS); }

/* Called with mode_lock held: the timer fires at the earliest frame a commit or vblank event waits for. */
static void frame_timer_arm(void) {
    uint64_t earliest = UINT64_MAX;
    for (unsigned output = 0; output < output_count; output++) {
        if (!commit_pending(output)) continue;
        uint64_t start = frame_start(output, pending[output].target);
        if (start < earliest) earliest = start;
    }
    for (unsigned slot = 0; slot < VBLANK_SLOTS; slot++) {
        if (!vblank_events[slot].file) continue;
        uint64_t start = frame_start(vblank_events[slot].output, vblank_events[slot].target);
        if (start < earliest) earliest = start;
    }
    if (earliest == UINT64_MAX) timer_event_cancel(&frame_timer);
    else if (earliest <= system_timer_nanoseconds()) display_work_signal(DISPLAY_WORK_FRAME);
    else timer_event_arm(&frame_timer, earliest);
}

/* A queued commit holds the framebuffers it will show, so neither RMFB nor CLOSEFB frees them early. */
static void plan_framebuffers_reference(const kms_plan_t *plan) {
    if (plan->primary == PRIMARY_SET) framebuffer_reference(framebuffer_find(plan->framebuffer_id));
    if (plan->overlay == OVERLAY_SET) framebuffer_reference(framebuffer_find(plan->overlay_plane.fb_id));
    if (plan->cursor == CURSOR_SET) framebuffer_reference(framebuffer_find(plan->cursor_framebuffer_id));
}

static void plan_framebuffers_release(const kms_plan_t *plan) {
    if (plan->primary == PRIMARY_SET) framebuffer_release(framebuffer_find(plan->framebuffer_id));
    if (plan->overlay == OVERLAY_SET) framebuffer_release(framebuffer_find(plan->overlay_plane.fb_id));
    if (plan->cursor == CURSOR_SET) framebuffer_release(framebuffer_find(plan->cursor_framebuffer_id));
}

/* RMFB of a framebuffer a queued commit will show: like Linux, that plane ends up disabled instead. */
static void pending_forget(unsigned output, uint32_t framebuffer_id) {
    if (!commit_pending(output)) return;
    kms_plan_t *plan = &pending[output].plan;
    drm_framebuffer_t *framebuffer = framebuffer_find(framebuffer_id);
    if (plan->primary == PRIMARY_SET && plan->framebuffer_id == framebuffer_id) {
        plan->primary = PRIMARY_DISABLE;
        framebuffer_release(framebuffer);
    }
    if (plan->overlay == OVERLAY_SET && plan->overlay_plane.fb_id == framebuffer_id) {
        plan->overlay = OVERLAY_DISABLE;
        framebuffer_release(framebuffer);
    }
    if (plan->cursor == CURSOR_SET && plan->cursor_framebuffer_id == framebuffer_id) {
        plan->cursor = CURSOR_HIDE;
        framebuffer_release(framebuffer);
    }
}

/* Like Linux nonblocking atomic commits: the plan is applied when the output's next frame begins. */
static void commit_queue(const commit_request_t *request, const kms_plan_t *plan) {
    int event = (request->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    pending[request->output] = (pending_commit_t){
        request->file, frame_sequence(request->output) + 1, *plan, event, request->cookie
    };
    plan_framebuffers_reference(plan);
    drm_file_activate(request->file);
    if (event) drm_event_reserve(request->file);
    frame_timer_arm();
}

static int cursor_image_valid(const gem_object_t *image) {
    return image && image->pitch == CURSOR_PITCH && image->size >= (uint64_t)CURSOR_PITCH * DRM_CURSOR_SIZE &&
           image->guest_memory.run_count;
}

static int64_t cursor_apply(unsigned output, const kms_plan_t *plan) {
    struct drm_mode_cursor2 request = {
        .flags = plan->cursor == CURSOR_MOVE ? DRM_MODE_CURSOR_MOVE : DRM_MODE_CURSOR_BO,
        .crtc_id = output_id(output, DRM_CRTC_ID), .x = plan->cursor_x, .y = plan->cursor_y,
        .width = DRM_CURSOR_SIZE, .height = DRM_CURSOR_SIZE, .hot_x = plan->hotspot_x, .hot_y = plan->hotspot_y
    };
    gem_object_t *image = NULL;
    if (plan->cursor == CURSOR_SET) {
        drm_framebuffer_t *framebuffer = framebuffer_find(plan->cursor_framebuffer_id);
        if (!framebuffer) return -ENOENT;
        image = framebuffer->object;
    }
    if (!drm_device.driver->cursor(output, image, &request)) return -EIO;
    heads[output].cursor = request;
    heads[output].cursor_owner = NULL;
    plane_framebuffer_set(&heads[output].cursor_framebuffer_id, plan->cursor == CURSOR_HIDE ? 0 : plan->cursor_framebuffer_id);
    return 0;
}

/* The overlay goes first so a modeset never meets an old shadow, and comes back last over the new primary. */
static int64_t plan_apply(unsigned output, const kms_plan_t *plan) {
    int64_t result = 0;
    if (plan->overlay == OVERLAY_DISABLE) overlay_disable(output);
    if (plan->primary == PRIMARY_DISABLE) result = scanout_disable(output);
    if (plan->primary == PRIMARY_SET) {
        drm_framebuffer_t *framebuffer = framebuffer_find(plan->framebuffer_id);
        result = framebuffer ? scanout_set(output, framebuffer, &(scanout_view_t){ plan->x, plan->y, &plan->mode }) : -ENOENT;
    }
    if (!result && plan->overlay == OVERLAY_SET) result = overlay_apply(output, plan->submitter, &plan->overlay_plane);
    if (!result && plan->cursor != CURSOR_KEEP) result = cursor_apply(output, plan);
    return result;
}

static int refresh_outputs(void) {
    if (!drm_device.driver->outputs) return 0;
    drm_display_t displays[OUTPUT_LIMIT];
    unsigned count = drm_device.driver->outputs(displays, 1);
    if (!count) return 0;
    for (unsigned i = 0; i < count && i < output_count; i++) {
        heads[i].mode_count = 0;
        if (displays[i].width && displays[i].height) {
            mode_build(&heads[i].modes[0], displays[i].width, displays[i].height, 1);
            heads[i].mode_count = 1;
        } else if (heads[i].enabled && scanout_disable(i)) scanout_forget(i);
        if (!i && heads[i].mode_count && (displays[i].width != firmware_framebuffer.width ||
            displays[i].height != firmware_framebuffer.height)) {
            mode_build(&heads[i].modes[1], firmware_framebuffer.width, firmware_framebuffer.height, 0);
            heads[i].mode_count = 2;
            firmware_mode_index = 1;
        } else if (!i) firmware_mode_index = 0;
    }
    return 1;
}

static void cancel_vblank(drm_file_t *file) {
    for (unsigned slot = 0; slot < VBLANK_SLOTS; slot++) if (vblank_events[slot].file == file) {
        vblank_events[slot].file = NULL;
        drm_event_unreserve(file);
    }
}

static int display_work_pending(void *unused) {
    (void)unused;
    return __atomic_load_n(&display_work, __ATOMIC_ACQUIRE) != 0;
}

/* Called with mode_lock held once the frame of the output's queued commit has begun; returns its submitter. */
static drm_file_t *commit_complete(unsigned output) {
    pending_commit_t *commit = &pending[output];
    drm_file_t *file = commit->file;
    if (plan_apply(output, &commit->plan)) serial_puts("[DRM] asynchronous commit failed\n");
    plan_framebuffers_release(&commit->plan);
    if (commit->event) {
        drm_event_unreserve(file);
        vblank_event_send(output, file, DRM_EVENT_FLIP_COMPLETE, commit->cookie);
    }
    commit->file = NULL;
    return file;
}

static void vblank_events_deliver(void) {
    for (unsigned slot = 0; slot < VBLANK_SLOTS; slot++) {
        drm_file_t *listener = vblank_events[slot].file;
        unsigned output = vblank_events[slot].output;
        if (!listener || (int32_t)(frame_sequence(output) - vblank_events[slot].target) < 0) continue;
        vblank_events[slot].file = NULL;
        drm_event_unreserve(listener);
        vblank_event_send(output, listener, DRM_EVENT_VBLANK, vblank_events[slot].cookie);
    }
}

static void display_worker(void) {
    for (;;) {
        wait_queue_wait(&display_wait, display_work_pending, NULL);
        uint32_t work = __atomic_exchange_n(&display_work, 0, __ATOMIC_ACQ_REL);
        drm_file_t *released[OUTPUT_LIMIT];
        unsigned released_count = 0;
        sleep_lock_acquire(&mode_lock);
        for (unsigned output = 0; output < output_count; output++)
            if (commit_pending(output) && (int32_t)(frame_sequence(output) - pending[output].target) >= 0)
                released[released_count++] = commit_complete(output);
        vblank_events_deliver();
        int changed = (work & DISPLAY_WORK_OUTPUTS) && refresh_outputs();
        frame_timer_arm();
        sleep_lock_release(&mode_lock);
        if (changed) drm_hotplug_notify();
        for (unsigned index = 0; index < released_count; index++) drm_file_deactivate(released[index]);
    }
}

static int64_t vblank_event_request(drm_file_t *file, unsigned output, uint32_t target, uint64_t cookie) {
    sleep_lock_acquire(&mode_lock);
    int64_t result = -ENOMEM;
    if (drm_event_space_available(file, 1) && worker_start()) {
        for (unsigned slot = 0; slot < VBLANK_SLOTS; slot++) {
            if (vblank_events[slot].file) continue;
            vblank_events[slot].output = output;
            vblank_events[slot].target = target;
            vblank_events[slot].cookie = cookie;
            vblank_events[slot].file = file;
            drm_event_reserve(file);
            frame_timer_arm();
            result = 0;
            break;
        }
    }
    sleep_lock_release(&mode_lock);
    return result;
}

/* Sleeps once to the known start of the target frame instead of polling the clock. */
static int64_t vblank_wait(unsigned output, uint32_t target, union drm_wait_vblank *wait) {
    uint64_t limit = system_timer_nanoseconds() + VBLANK_WAIT_LIMIT_NANOSECONDS;
    while ((int32_t)(target - frame_sequence(output)) > 0) {
        if (!heads[output].enabled) return -EINVAL;
        if (system_timer_nanoseconds() >= limit) return -EBUSY;
        uint64_t start = frame_start(output, target);
        sched_block_current(start < limit ? start : limit);
    }
    uint32_t sequence = frame_sequence(output);
    uint64_t time = frame_start(output, sequence);
    wait->reply.sequence = sequence;
    wait->reply.tval_sec = (int64_t)(time / NANOSECONDS_PER_SECOND);
    wait->reply.tval_usec = (int64_t)(time % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND);
    return 0;
}

/* Neither backend has a physical retrace interrupt: frames follow each mode's timing on the monotonic clock. */
int64_t drm_wait_vblank(drm_file_t *file, void *data) {
    union drm_wait_vblank *wait = data;
    uint32_t type = wait->request.type;
    unsigned output = (type & DRM_VBLANK_HIGH_CRTC_MASK) >> DRM_VBLANK_HIGH_CRTC_SHIFT;
    if (type & DRM_VBLANK_SECONDARY) output = 1;
    uint32_t allowed = DRM_VBLANK_RELATIVE | DRM_VBLANK_HIGH_CRTC_MASK | DRM_VBLANK_SECONDARY |
                       DRM_VBLANK_EVENT | DRM_VBLANK_NEXTONMISS;
    if (output >= output_count || (type & ~allowed)) return -EINVAL;
    if (!heads[output].enabled) return -EINVAL;
    uint32_t now = frame_sequence(output), target = wait->request.sequence;
    if (type & DRM_VBLANK_RELATIVE) target += now;
    if ((type & DRM_VBLANK_NEXTONMISS) && (int32_t)(target - now) <= 0) target = now + 1;
    if (type & DRM_VBLANK_EVENT) return vblank_event_request(file, output, target, wait->request.signal);
    return vblank_wait(output, target, wait);
}

int64_t drm_mode_cursor(drm_file_t *file, void *data) {
    struct drm_mode_cursor2 request = *(struct drm_mode_cursor2 *)data;
    if (!drm_device.driver->cursor) return -EOPNOTSUPP;
    if (!valid_id(request.crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(request.crtc_id);
    if (!request.flags || (request.flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE))) return -EINVAL;
    gem_object_t *image = NULL;
    if ((request.flags & DRM_MODE_CURSOR_BO) && request.handle) {
        if (request.width != DRM_CURSOR_SIZE || request.height != DRM_CURSOR_SIZE ||
            (uint32_t)request.hot_x >= DRM_CURSOR_SIZE || (uint32_t)request.hot_y >= DRM_CURSOR_SIZE) return -EINVAL;
        image = gem_object_lookup(file, request.handle);
        if (!image) return -ENOENT;
        if (!cursor_image_valid(image)) {
            gem_object_release(image);
            return -EINVAL;
        }
    }
    sleep_lock_acquire(&mode_lock);
    if (!(request.flags & DRM_MODE_CURSOR_MOVE)) {
        request.x = heads[output].cursor.x;
        request.y = heads[output].cursor.y;
    }
    int success = drm_device.driver->cursor(output, image, &request);
    if (success) {
        heads[output].cursor = request;
        if (request.flags & DRM_MODE_CURSOR_BO) {
            heads[output].cursor_owner = image ? file : NULL;
            plane_framebuffer_set(&heads[output].cursor_framebuffer_id, 0);
        }
    }
    sleep_lock_release(&mode_lock);
    if (image) gem_object_release(image);
    return success ? 0 : -EIO;
}

static int64_t page_flip_locked(unsigned output, drm_file_t *file, const struct drm_mode_crtc_page_flip *flip) {
    if (!heads[output].enabled) return -EINVAL;
    drm_framebuffer_t *framebuffer = framebuffer_find(flip->fb_id);
    if (!framebuffer) return -ENOENT;
    if (framebuffer->pixel_format != framebuffer_find(heads[output].framebuffer_id)->pixel_format) return -EINVAL;
    if (!viewport_fits(framebuffer, heads[output].x, heads[output].y, &heads[output].mode)) return -ENOSPC;
    int want_event = (flip->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    if (want_event && !drm_event_space_available(file, 1)) return -ENOMEM;
    int64_t result = scanout_set(output, framebuffer, &(scanout_view_t){ heads[output].x, heads[output].y, &heads[output].mode });
    if (!result && want_event) vblank_event_send(output, file, DRM_EVENT_FLIP_COMPLETE, flip->user_data);
    return result;
}

int64_t drm_mode_page_flip(drm_file_t *file, void *data) {
    struct drm_mode_crtc_page_flip *flip = data;
    if (!valid_id(flip->crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(flip->crtc_id);
    if ((flip->flags & ~(uint32_t)DRM_MODE_PAGE_FLIP_FLAGS) || (flip->flags & DRM_MODE_PAGE_FLIP_ASYNC) || flip->reserved)
        return -EINVAL;
    sleep_lock_acquire(&mode_lock);
    int64_t result = commit_pending(output) ? -EBUSY : page_flip_locked(output, file, flip);
    sleep_lock_release(&mode_lock);
    return result;
}

static int64_t clips_flush(const drm_framebuffer_t *framebuffer, const struct drm_mode_fb_dirty_cmd *dirty,
                           const struct drm_clip_rect *clips, int copy_pairs) {
    if (!dirty->num_clips) {
        drm_rectangle_t whole = { 0, 0, framebuffer->width, framebuffer->height };
        return framebuffer_flush(framebuffer, &whole);
    }
    for (uint32_t index = (uint32_t)copy_pairs; index < dirty->num_clips; index += 1u + (uint32_t)copy_pairs) {
        struct drm_clip_rect clip = clips[index];
        uint32_t right = clip.x2 < framebuffer->width ? clip.x2 : framebuffer->width;
        uint32_t bottom = clip.y2 < framebuffer->height ? clip.y2 : framebuffer->height;
        if (clip.x1 >= right || clip.y1 >= bottom) continue;
        drm_rectangle_t damage = { clip.x1, clip.y1, right - clip.x1, bottom - clip.y1 };
        int64_t result = framebuffer_flush(framebuffer, &damage);
        if (result) return result;
    }
    return 0;
}

/* The clips are copied before the mode lock: a fault on user memory may sleep. */
int64_t drm_mode_dirtyfb(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_fb_dirty_cmd *dirty = data;
    if ((dirty->flags & ~(uint32_t)DRM_MODE_FB_DIRTY_FLAGS) || dirty->num_clips > DRM_MODE_FB_DIRTY_MAX_CLIPS) return -EINVAL;
    int copy_pairs = (dirty->flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) != 0;
    if (copy_pairs && dirty->num_clips % 2) return -EINVAL;
    uint64_t clips_length = (uint64_t)dirty->num_clips * sizeof(struct drm_clip_rect);
    struct drm_clip_rect *clips = NULL;
    if (dirty->num_clips) {
        clips = kmalloc(clips_length);
        if (!clips) return -ENOMEM;
        if (copy_from_user(clips, dirty->clips_ptr, clips_length) < 0) { kfree(clips); return -EFAULT; }
    }
    sleep_lock_acquire(&mode_lock);
    drm_framebuffer_t *framebuffer = framebuffer_find(dirty->fb_id);
    int64_t result = framebuffer ? 0 : -ENOENT;
    for (unsigned i = 0; i < output_count && !result; i++) {
        if (!heads[i].enabled) continue;
        if (heads[i].overlay.fb_id && (heads[i].overlay.fb_id == dirty->fb_id || heads[i].framebuffer_id == dirty->fb_id))
            result = compose(i, framebuffer_find(heads[i].framebuffer_id), heads[i].x, heads[i].y);
        else if (heads[i].framebuffer_id == dirty->fb_id)
            result = clips_flush(framebuffer, dirty, clips, copy_pairs);
    }
    sleep_lock_release(&mode_lock);
    kfree(clips);
    return result;
}

/* ── Framebuffer objects ────────────────────────────────────────────────── */

static int framebuffer_layout_valid(const struct drm_mode_fb_cmd2 *command, const gem_object_t *object) {
    return !command->offsets[0] && command->pitches[0] >= command->width * DRM_BYTES_PER_PIXEL &&
           (!object->pitch || command->pitches[0] == object->pitch) &&
           (uint64_t)command->pitches[0] * command->height <= object->size;
}

/* The new framebuffer takes over the caller's reference on object. */
static int64_t framebuffer_insert(drm_file_t *file, struct drm_mode_fb_cmd2 *command, gem_object_t *object) {
    drm_framebuffer_t *framebuffer = kmalloc(sizeof(drm_framebuffer_t));
    if (!framebuffer) return -ENOMEM;
    framebuffer->reference_count = 1;
    framebuffer->owner = file;
    framebuffer->object = object;
    framebuffer->resource_id = object->resource_id;
    framebuffer->width = command->width;
    framebuffer->height = command->height;
    framebuffer->pitch = command->pitches[0];
    framebuffer->pixel_format = command->pixel_format;
    framebuffer->host_owns_contents = object->is_3d;
    sleep_lock_acquire(&mode_lock);
    int added = id_table_allocate(&framebuffers, framebuffer, &framebuffer->id);
    sleep_lock_release(&mode_lock);
    if (!added) { kfree(framebuffer); return -ENOMEM; }
    command->fb_id = framebuffer->id;
    return 0;
}

static int64_t framebuffer_add(drm_file_t *file, struct drm_mode_fb_cmd2 *command) {
    if (command->flags) return -EINVAL;
    if (command->pixel_format != DRM_FORMAT_XRGB8888 && command->pixel_format != DRM_FORMAT_ARGB8888) return -EINVAL;
    if (command->width < DRM_DIMENSION_MIN || command->width > DRM_DIMENSION_MAX ||
        command->height < DRM_DIMENSION_MIN || command->height > DRM_DIMENSION_MAX) return -EINVAL;
    gem_object_t *object = gem_object_lookup(file, command->handles[0]);
    if (!object) return -ENOENT;
    int64_t result = framebuffer_layout_valid(command, object) ? framebuffer_insert(file, command, object) : -EINVAL;
    if (result) gem_object_release(object);
    return result;
}

int64_t drm_mode_addfb2(drm_file_t *file, void *data) {
    return framebuffer_add(file, (struct drm_mode_fb_cmd2 *)data);
}

int64_t drm_mode_addfb(drm_file_t *file, void *data) {
    struct drm_mode_fb_cmd *legacy = data;
    struct drm_mode_fb_cmd2 command;
    drm_zero(&command, sizeof(command));
    if (legacy->bpp == BITS_PER_PIXEL && legacy->depth == LEGACY_DEPTH_XRGB) command.pixel_format = DRM_FORMAT_XRGB8888;
    else if (legacy->bpp == BITS_PER_PIXEL && legacy->depth == LEGACY_DEPTH_ARGB) command.pixel_format = DRM_FORMAT_ARGB8888;
    else return -EINVAL;
    command.width = legacy->width;
    command.height = legacy->height;
    command.handles[0] = legacy->handle;
    command.pitches[0] = legacy->pitch;
    int64_t result = framebuffer_add(file, &command);
    legacy->fb_id = command.fb_id;
    return result;
}

/* Only the creating file may remove a framebuffer (Linux checks file_priv->fbs). */
int64_t drm_mode_rmfb(drm_file_t *file, void *data) {
    sleep_lock_acquire(&mode_lock);
    drm_framebuffer_t *framebuffer = framebuffer_find(*(uint32_t *)data);
    int64_t result = framebuffer && framebuffer->owner == file ? 0 : -ENOENT;
    if (!result) framebuffer_remove(framebuffer);
    sleep_lock_release(&mode_lock);
    return result;
}

/* ── Dumb buffers ───────────────────────────────────────────────────────── */

/* Like Linux drm_mode_create_dumb, only the pitch and size limit the dimensions (textures may exceed the scanout limit). */
int64_t drm_mode_create_dumb(drm_file_t *file, void *data) {
    struct drm_mode_create_dumb *dumb = data;
    if (!dumb->width || !dumb->height || !dumb->bpp || dumb->flags) return -EINVAL;
    if (dumb->bpp != BITS_PER_PIXEL || dumb->width > UINT32_MAX / DRM_BYTES_PER_PIXEL) return -EINVAL;
    uint32_t pitch = dumb->width * DRM_BYTES_PER_PIXEL;
    gem_object_t *object;
    int64_t result = gem_object_create(file, (uint64_t)pitch * dumb->height, 1, &object);
    if (result) return result;
    object->pitch = pitch;
    uint64_t size = object->size;
    if (drm_device.driver->dumb_create)
        object->host_resource_created = drm_device.driver->dumb_create(object, dumb->width, dumb->height);
    result = gem_object_publish(file, object, &dumb->handle);
    if (result) return result;
    dumb->pitch = pitch;
    dumb->size = size;
    return 0;
}

int64_t drm_mode_map_dumb(drm_file_t *file, void *data) {
    struct drm_mode_map_dumb *map = data;
    gem_object_t *object = gem_object_lookup(file, map->handle);
    if (!object) return -ENOENT;
    map->offset = gem_object_map_offset(object);
    gem_object_release(object);
    return 0;
}

int64_t drm_mode_destroy_dumb(drm_file_t *file, void *data) {
    return drm_handle_close(file, ((struct drm_mode_destroy_dumb *)data)->handle);
}

/* Primary plane and framebuffer queries. Only the current master can acquire GEM handles. */
int64_t drm_mode_getfb2(drm_file_t *file, void *data) {
    struct drm_mode_fb_cmd2 *query = data;
    sleep_lock_acquire(&mode_lock);
    drm_framebuffer_t *fb = framebuffer_find(query->fb_id);
    int64_t result = -ENOENT;
    if (fb) {
        *query = (struct drm_mode_fb_cmd2){
            .fb_id = fb->id, .width = fb->width, .height = fb->height,
            .pixel_format = fb->pixel_format, .pitches = { fb->pitch }
        };
        result = fb->object && drm_master() == file
            ? drm_handle_duplicate(file, fb->object, &query->handles[0]) : 0;
    }
    sleep_lock_release(&mode_lock);
    return result;
}

int64_t drm_mode_getfb(drm_file_t *file, void *data) {
    struct drm_mode_fb_cmd *query = data;
    struct drm_mode_fb_cmd2 fb = { .fb_id = query->fb_id };
    int64_t result = drm_mode_getfb2(file, &fb);
    if (result) return result;
    *query = (struct drm_mode_fb_cmd){
        fb.fb_id, fb.width, fb.height, fb.pitches[0], BITS_PER_PIXEL,
        fb.pixel_format == DRM_FORMAT_ARGB8888 ? LEGACY_DEPTH_ARGB : LEGACY_DEPTH_XRGB, fb.handles[0]
    };
    return 0;
}

/* Like Linux 6.8: a virtualized cursor plane reaches atomic clients only once they handle the hotspot. */
static int cursor_plane_visible(const drm_file_t *file) {
    return drm_device.driver->cursor && file->universal_planes && (!file->atomic_modeset || file->cursor_plane_hotspot);
}

#define PLANE_KIND_COUNT 3
int64_t drm_mode_getplaneresources(drm_file_t *file, void *data) {
    struct drm_mode_get_plane_res *query = data;
    static const uint32_t kinds[PLANE_KIND_COUNT] = { DRM_PLANE_ID, DRM_OVERLAY_ID, DRM_CURSOR_PLANE_ID };
    int listed[PLANE_KIND_COUNT] = { file->universal_planes, 1, cursor_plane_visible(file) };
    uint32_t count = 0;
    for (unsigned kind = 0; kind < PLANE_KIND_COUNT; kind++) {
        if (!listed[kind]) continue;
        for (unsigned output = 0; output < output_count; output++)
            if (id_store(query->plane_id_ptr, query->count_planes, count++, output_id(output, kinds[kind]))) return -EFAULT;
    }
    query->count_planes = count;
    return 0;
}

int64_t drm_mode_getplane(drm_file_t *file, void *data) {
    struct drm_mode_get_plane *query = data;
    int overlay = valid_id(query->plane_id, DRM_OVERLAY_ID);
    int cursor = valid_id(query->plane_id, DRM_CURSOR_PLANE_ID) && cursor_plane_visible(file);
    if (!overlay && !cursor && !valid_id(query->plane_id, DRM_PLANE_ID)) return -ENOENT;
    unsigned output = output_index(query->plane_id);
    const uint32_t *offered = cursor ? &formats[1] : formats;   /* cursor ARGB8888, overlay XRGB8888, primary both */
    unsigned count = overlay || cursor ? 1 : sizeof(formats) / sizeof(formats[0]);
    if (query->count_format_types >= count && copy_to_user(query->format_type_ptr, offered, count * sizeof(*offered)) < 0)
        return -EFAULT;
    query->count_format_types = count;
    query->possible_crtcs = DRM_CRTC_MASK << output;
    query->gamma_size = 0;
    sleep_lock_acquire(&mode_lock);
    query->crtc_id = heads[output].enabled ? output_id(output, DRM_CRTC_ID) : 0;
    query->fb_id = heads[output].enabled ? heads[output].framebuffer_id : 0;
    if (overlay) {
        query->fb_id = heads[output].overlay.fb_id;
        query->crtc_id = heads[output].overlay.crtc_id;
    }
    if (cursor) {
        query->fb_id = heads[output].cursor_framebuffer_id;
        query->crtc_id = query->fb_id ? output_id(output, DRM_CRTC_ID) : 0;
    }
    sleep_lock_release(&mode_lock);
    return 0;
}

/* Mode blobs are copied under mode_lock. Commits canonicalize the timing to an advertised mode. */
static const struct drm_mode_modeinfo *blob_lookup(uint32_t id) {
    unsigned output = output_index(id);
    unsigned index = id % OUTPUT_STRIDE - DRM_FIRST_MODE_ID;
    if (output < output_count && index < heads[output].mode_count) return &heads[output].modes[index];
    uint32_t slot = id - FIRST_USER_BLOB;
    if (slot >= MODE_BLOB_LIMIT || !mode_blobs[slot].owner) return NULL;
    return &mode_blobs[slot].mode;
}

int64_t drm_mode_createpropblob(drm_file_t *file, void *data) {
    struct drm_mode_create_blob *request = data;
    struct drm_mode_modeinfo mode;
    if (request->length != sizeof(mode)) return -EINVAL;
    if (copy_from_user(&mode, request->data, sizeof(mode)) < 0) return -EFAULT;
    sleep_lock_acquire(&mode_lock);
    int64_t result = -ENOSPC;
    for (unsigned i = 0; i < MODE_BLOB_LIMIT; i++) {
        if (mode_blobs[i].owner) continue;
        mode_blobs[i] = (mode_blob_t){ file, mode };
        request->blob_id = FIRST_USER_BLOB + i;
        result = 0;
        break;
    }
    sleep_lock_release(&mode_lock);
    return result;
}

int64_t drm_mode_destroypropblob(drm_file_t *file, void *data) {
    struct drm_mode_destroy_blob *request = data;
    uint32_t slot = request->blob_id - FIRST_USER_BLOB;
    if (slot >= MODE_BLOB_LIMIT) return -ENOENT;
    sleep_lock_acquire(&mode_lock);
    int64_t result = -ENOENT;
    if (mode_blobs[slot].owner == file) {
        mode_blobs[slot].owner = NULL;
        result = 0;
    }
    sleep_lock_release(&mode_lock);
    return result;
}

int64_t drm_mode_getpropblob(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_get_blob *query = data;
    struct drm_mode_modeinfo mode;
    sleep_lock_acquire(&mode_lock);
    const struct drm_mode_modeinfo *blob = blob_lookup(query->blob_id);
    if (blob) mode = *blob;
    sleep_lock_release(&mode_lock);
    if (!blob) return -ENOENT;
    if (query->length == sizeof(mode) && copy_to_user(query->data, &mode, sizeof(mode)) < 0) return -EFAULT;
    query->length = sizeof(mode);
    return 0;
}

enum property_index {
    PLANE_TYPE, FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H,
    CRTC_X, CRTC_Y, CRTC_W, CRTC_H, HOTSPOT_X, HOTSPOT_Y, ACTIVE, MODE_ID, PROPERTY_COUNT
};
#define PROPERTY_BASE 0x40000000U
#define OVERLAY_PLANE 0U
#define PRIMARY_PLANE 1U
#define CURSOR_PLANE 2U
#define PLANE_TYPE_COUNT 3
#define DRM_MODE_OBJECT_FB 0xfbfbfbfbU
static const struct {
    char name[32];
    uint32_t kind, count;
    uint64_t values[PLANE_TYPE_COUNT];
} properties[PROPERTY_COUNT] = {
    [PLANE_TYPE] = { "type", DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE, PLANE_TYPE_COUNT,
                     { OVERLAY_PLANE, PRIMARY_PLANE, CURSOR_PLANE } },
    [FB_ID] = { "FB_ID", DRM_MODE_PROP_OBJECT, 1, { DRM_MODE_OBJECT_FB } },
    [CRTC_ID] = { "CRTC_ID", DRM_MODE_PROP_OBJECT, 1, { DRM_MODE_OBJECT_CRTC } },
    [SRC_X] = { "SRC_X", DRM_MODE_PROP_RANGE, 2, { 0, UINT32_MAX } },
    [SRC_Y] = { "SRC_Y", DRM_MODE_PROP_RANGE, 2, { 0, UINT32_MAX } },
    [SRC_W] = { "SRC_W", DRM_MODE_PROP_RANGE, 2, { 0, UINT32_MAX } },
    [SRC_H] = { "SRC_H", DRM_MODE_PROP_RANGE, 2, { 0, UINT32_MAX } },
    [CRTC_X] = { "CRTC_X", DRM_MODE_PROP_SIGNED_RANGE, 2, { (uint64_t)INT32_MIN, INT32_MAX } },
    [CRTC_Y] = { "CRTC_Y", DRM_MODE_PROP_SIGNED_RANGE, 2, { (uint64_t)INT32_MIN, INT32_MAX } },
    [CRTC_W] = { "CRTC_W", DRM_MODE_PROP_RANGE, 2, { 0, INT32_MAX } },
    [CRTC_H] = { "CRTC_H", DRM_MODE_PROP_RANGE, 2, { 0, INT32_MAX } },
    [HOTSPOT_X] = { "HOTSPOT_X", DRM_MODE_PROP_SIGNED_RANGE, 2, { (uint64_t)INT32_MIN, INT32_MAX } },
    [HOTSPOT_Y] = { "HOTSPOT_Y", DRM_MODE_PROP_SIGNED_RANGE, 2, { (uint64_t)INT32_MIN, INT32_MAX } },
    [ACTIVE] = { "ACTIVE", DRM_MODE_PROP_RANGE, 2, { 0, 1 } },
    [MODE_ID] = { "MODE_ID", DRM_MODE_PROP_BLOB, 0, { 0 } }
};

int64_t drm_mode_getproperty(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_get_property *query = data;
    unsigned index = query->prop_id - PROPERTY_BASE;
    if (index >= PROPERTY_COUNT) return -ENOENT;
    uint32_t count = properties[index].count;
    query->flags = properties[index].kind | (index == PLANE_TYPE ? 0 : DRM_MODE_PROP_ATOMIC);
    drm_copy(query->name, properties[index].name, sizeof(query->name));
    if (count && query->count_values >= count &&
        copy_to_user(query->values_ptr, properties[index].values, count * sizeof(uint64_t)) < 0) return -EFAULT;
    query->count_values = count;
    if (index == PLANE_TYPE && query->count_enum_blobs >= PLANE_TYPE_COUNT) {
        struct drm_mode_property_enum types[PLANE_TYPE_COUNT] = {
            { OVERLAY_PLANE, "Overlay" }, { PRIMARY_PLANE, "Primary" }, { CURSOR_PLANE, "Cursor" }
        };
        if (copy_to_user(query->enum_blob_ptr, types, sizeof(types)) < 0) return -EFAULT;
    }
    query->count_enum_blobs = index == PLANE_TYPE ? PLANE_TYPE_COUNT : 0;
    return 0;
}

/* The atomic state of one output: CRTC and primary plane share an array, as their property sets do not overlap. */
typedef struct {
    uint64_t value[PROPERTY_COUNT];     /* primary plane and CRTC */
    uint64_t overlay[PROPERTY_COUNT];
    uint64_t cursor[PROPERTY_COUNT];
    uint64_t connector_crtc;
} kms_state_t;

static uint32_t advertised_mode(unsigned output, const struct drm_mode_modeinfo *mode) {
    for (unsigned i = 0; i < heads[output].mode_count; i++) {
        const struct drm_mode_modeinfo *m = &heads[output].modes[i];
        if (mode->clock == m->clock && mode->flags == m->flags &&
            mode->hdisplay == m->hdisplay && mode->vdisplay == m->vdisplay &&
            mode->hsync_start == m->hsync_start && mode->hsync_end == m->hsync_end &&
            mode->vsync_start == m->vsync_start && mode->vsync_end == m->vsync_end &&
            mode->htotal == m->htotal && mode->vtotal == m->vtotal &&
            mode->hskew == m->hskew && mode->vscan == m->vscan) return output_id(output, DRM_FIRST_MODE_ID + i);
    }
    return 0;
}

/* Signed properties travel as sign-extended 64-bit values, like Linux signed ranges. */
static uint64_t signed_value(int32_t value) { return (uint64_t)(int64_t)value; }

static int signed_value_valid(uint64_t value) {
    return (int64_t)value >= INT32_MIN && (int64_t)value <= INT32_MAX;
}

static void plane_values_set(uint64_t *values, const struct drm_mode_set_plane *plane) {
    values[FB_ID] = plane->fb_id;
    values[CRTC_ID] = plane->fb_id ? plane->crtc_id : 0;
    values[CRTC_X] = signed_value(plane->crtc_x);
    values[CRTC_Y] = signed_value(plane->crtc_y);
    values[CRTC_W] = plane->crtc_w;
    values[CRTC_H] = plane->crtc_h;
    values[SRC_X] = plane->src_x;
    values[SRC_Y] = plane->src_y;
    values[SRC_W] = plane->src_w;
    values[SRC_H] = plane->src_h;
}

static void cursor_snapshot(unsigned output, uint64_t *cursor) {
    cursor[PLANE_TYPE] = CURSOR_PLANE;
    uint32_t framebuffer_id = heads[output].cursor_framebuffer_id;
    if (!framebuffer_id) return;
    cursor[FB_ID] = framebuffer_id;
    cursor[CRTC_ID] = output_id(output, DRM_CRTC_ID);
    cursor[CRTC_X] = signed_value(heads[output].cursor.x);
    cursor[CRTC_Y] = signed_value(heads[output].cursor.y);
    cursor[CRTC_W] = cursor[CRTC_H] = DRM_CURSOR_SIZE;
    cursor[SRC_W] = cursor[SRC_H] = (uint64_t)DRM_CURSOR_SIZE * FIXED_ONE;
    cursor[HOTSPOT_X] = signed_value(heads[output].cursor.hot_x);
    cursor[HOTSPOT_Y] = signed_value(heads[output].cursor.hot_y);
}

static void state_snapshot(unsigned output, kms_state_t *state) {
    *state = (kms_state_t){ .value = { [PLANE_TYPE] = PRIMARY_PLANE }, .overlay = { [PLANE_TYPE] = OVERLAY_PLANE } };
    cursor_snapshot(output, state->cursor);
    if (heads[output].overlay.fb_id) plane_values_set(state->overlay, &heads[output].overlay);
    if (!heads[output].enabled) return;
    state->connector_crtc = output_id(output, DRM_CRTC_ID);
    uint64_t *v = state->value;
    v[ACTIVE] = 1;
    v[MODE_ID] = advertised_mode(output, &heads[output].mode);
    v[FB_ID] = heads[output].framebuffer_id;
    v[CRTC_ID] = output_id(output, DRM_CRTC_ID);
    v[CRTC_W] = heads[output].mode.hdisplay;
    v[CRTC_H] = heads[output].mode.vdisplay;
    v[SRC_X] = (uint64_t)heads[output].x * FIXED_ONE;
    v[SRC_Y] = (uint64_t)heads[output].y * FIXED_ONE;
    v[SRC_W] = v[CRTC_W] * FIXED_ONE;
    v[SRC_H] = v[CRTC_H] * FIXED_ONE;
}

static uint32_t object_type(const drm_file_t *file, uint32_t id) {
    if (output_index(id) >= output_count) return 0;
    id %= OUTPUT_STRIDE;
    if (id == DRM_CRTC_ID) return DRM_MODE_OBJECT_CRTC;
    if (id == DRM_CONNECTOR_ID) return DRM_MODE_OBJECT_CONNECTOR;
    if (id == DRM_PLANE_ID || id == DRM_OVERLAY_ID) return DRM_MODE_OBJECT_PLANE;
    if (id == DRM_CURSOR_PLANE_ID && cursor_plane_visible(file)) return DRM_MODE_OBJECT_PLANE;
    return 0;
}

static int property_attached(uint32_t id, unsigned index) {
    id %= OUTPUT_STRIDE;
    if (id == DRM_PLANE_ID || id == DRM_OVERLAY_ID) return index <= CRTC_H;
    if (id == DRM_CURSOR_PLANE_ID) return index <= HOTSPOT_Y;
    if (id == DRM_CRTC_ID) return index == ACTIVE || index == MODE_ID;
    return id == DRM_CONNECTOR_ID && index == CRTC_ID;
}

/* The values of one object; the connector's single property is read through connector_crtc. */
static uint64_t *state_values(kms_state_t *state, uint32_t object) {
    uint32_t kind = object % OUTPUT_STRIDE;
    if (kind == DRM_OVERLAY_ID) return state->overlay;
    if (kind == DRM_CURSOR_PLANE_ID) return state->cursor;
    return state->value;
}

static int64_t object_properties(drm_file_t *file, struct drm_mode_obj_get_properties *request) {
    uint32_t type = object_type(file, request->obj_id);
    if (!type || (request->obj_type && request->obj_type != type)) return -ENOENT;
    kms_state_t state;
    sleep_lock_acquire(&mode_lock);
    state_snapshot(output_index(request->obj_id), &state);
    sleep_lock_release(&mode_lock);
    int connector = request->obj_id % OUTPUT_STRIDE == DRM_CONNECTOR_ID;
    const uint64_t *source = state_values(&state, request->obj_id);
    uint32_t ids[PROPERTY_COUNT], count = 0;
    uint64_t values[PROPERTY_COUNT];
    for (unsigned index = 0; index < PROPERTY_COUNT; index++) {
        if (!property_attached(request->obj_id, index) || (!file->atomic_modeset && index != PLANE_TYPE)) continue;
        ids[count] = PROPERTY_BASE + index;
        values[count++] = connector ? state.connector_crtc : source[index];
    }
    if (count && request->count_props >= count &&
        (copy_to_user(request->props_ptr, ids, count * sizeof(*ids)) < 0 ||
         copy_to_user(request->prop_values_ptr, values, count * sizeof(*values)) < 0)) return -EFAULT;
    request->count_props = count;
    return 0;
}

int64_t drm_mode_obj_getproperties(drm_file_t *file, void *data) {
    return object_properties(file, data);
}

static int values_equal(const uint64_t *first, const uint64_t *second) {
    for (unsigned index = 0; index < PROPERTY_COUNT; index++) if (first[index] != second[index]) return 0;
    return 1;
}

/* Full-screen scanout only: no scaling, no cropping beyond the buffer and no fractional offsets. */
static int64_t primary_geometry_check(unsigned output, const kms_state_t *state, const struct drm_mode_modeinfo *mode) {
    const uint64_t *v = state->value;
    if (v[CRTC_X] || v[CRTC_Y] || v[CRTC_W] != mode->hdisplay || v[CRTC_H] != mode->vdisplay ||
        v[SRC_W] != v[CRTC_W] * FIXED_ONE || v[SRC_H] != v[CRTC_H] * FIXED_ONE ||
        v[SRC_X] > UINT32_MAX || v[SRC_Y] > UINT32_MAX || (v[SRC_X] | v[SRC_Y]) % FIXED_ONE) return -EINVAL;
    drm_framebuffer_t *fb = framebuffer_find((uint32_t)v[FB_ID]);
    if (!fb) return -ENOENT;
    if (!viewport_fits(fb, (uint32_t)(v[SRC_X] / FIXED_ONE), (uint32_t)(v[SRC_Y] / FIXED_ONE), mode)) return -ENOSPC;
    int overlay_stays = heads[output].shadow.object && state->overlay[FB_ID];
    if (overlay_stays && (mode->hdisplay != heads[output].shadow.width || mode->vdisplay != heads[output].shadow.height ||
        !fb->object || fb->host_owns_contents)) return -EBUSY;
    return 0;
}

/* The primary plane and the CRTC: an unchanged pipeline stays as it is, and disconnected outputs stay off. */
static int64_t primary_plan(const commit_request_t *request, const kms_state_t *state, const kms_state_t *current,
                            kms_plan_t *plan) {
    unsigned output = request->output;
    const uint64_t *v = state->value;
    int event = (request->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    int modeset = (request->flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0;
    if (v[ACTIVE] > 1 || v[MODE_ID] > UINT32_MAX || v[FB_ID] > UINT32_MAX) return -EINVAL;
    if (values_equal(v, current->value) && state->connector_crtc == current->connector_crtc)
        return event && !v[ACTIVE] ? -EINVAL : 0;
    if (!v[ACTIVE]) {
        if (v[MODE_ID] || v[FB_ID] || v[CRTC_ID] || state->connector_crtc || event) return -EINVAL;
        if (heads[output].enabled && !modeset) return -EINVAL;
        if (heads[output].enabled) plan->primary = PRIMARY_DISABLE;
        return 0;
    }
    uint32_t crtc = output_id(output, DRM_CRTC_ID);
    if (v[CRTC_ID] != crtc || state->connector_crtc != crtc || !v[FB_ID]) return -EINVAL;
    const struct drm_mode_modeinfo *mode = blob_lookup((uint32_t)v[MODE_ID]);
    if (!mode || !advertised_mode(output, mode)) return -EINVAL;
    if ((!heads[output].enabled || advertised_mode(output, mode) != advertised_mode(output, &heads[output].mode)) &&
        !modeset) return -EINVAL;
    int64_t result = primary_geometry_check(output, state, mode);
    if (result) return result;
    plan->primary = PRIMARY_SET;
    plan->framebuffer_id = (uint32_t)v[FB_ID];
    plan->x = (uint32_t)(v[SRC_X] / FIXED_ONE);
    plan->y = (uint32_t)(v[SRC_Y] / FIXED_ONE);
    plan->mode = *mode;
    return 0;
}

static int plane_values_valid(const uint64_t *values) {
    if (values[FB_ID] > UINT32_MAX || !signed_value_valid(values[CRTC_X]) || !signed_value_valid(values[CRTC_Y])) return 0;
    for (unsigned index = SRC_X; index <= SRC_H; index++) if (values[index] > UINT32_MAX) return 0;
    return values[CRTC_W] <= INT32_MAX && values[CRTC_H] <= INT32_MAX;
}

/* The software overlay is composed over the primary plane the same commit leaves on the output. */
static int64_t overlay_plan(unsigned output, const kms_state_t *state, const kms_state_t *current, kms_plan_t *plan) {
    const uint64_t *o = state->overlay;
    if (values_equal(o, current->overlay)) return 0;
    if (!o[FB_ID]) {
        if (o[CRTC_ID]) return -EINVAL;
        plan->overlay = OVERLAY_DISABLE;
        return 0;
    }
    if (!state->value[ACTIVE] || o[CRTC_ID] != output_id(output, DRM_CRTC_ID) || !plane_values_valid(o)) return -EINVAL;
    struct drm_mode_set_plane overlay = {
        .plane_id = output_id(output, DRM_OVERLAY_ID), .crtc_id = (uint32_t)o[CRTC_ID], .fb_id = (uint32_t)o[FB_ID],
        .crtc_x = (int32_t)o[CRTC_X], .crtc_y = (int32_t)o[CRTC_Y],
        .crtc_w = (uint32_t)o[CRTC_W], .crtc_h = (uint32_t)o[CRTC_H],
        .src_x = (uint32_t)o[SRC_X], .src_y = (uint32_t)o[SRC_Y], .src_w = (uint32_t)o[SRC_W], .src_h = (uint32_t)o[SRC_H]
    };
    const struct drm_mode_modeinfo *mode = plan->primary == PRIMARY_SET ? &plan->mode : &heads[output].mode;
    int64_t result = overlay_check(&overlay, framebuffer_find((uint32_t)state->value[FB_ID]), mode);
    if (result) return result;
    plan->overlay = OVERLAY_SET;
    plan->overlay_plane = overlay;
    return 0;
}

/* A 64x64 image shown unscaled anywhere on the CRTC, partly off screen too. */
static int64_t cursor_geometry_check(unsigned output, const uint64_t *c) {
    uint64_t size = (uint64_t)DRM_CURSOR_SIZE * FIXED_ONE;
    if (c[FB_ID] > UINT32_MAX || c[CRTC_ID] != output_id(output, DRM_CRTC_ID) ||
        c[CRTC_W] != DRM_CURSOR_SIZE || c[CRTC_H] != DRM_CURSOR_SIZE ||
        c[SRC_X] || c[SRC_Y] || c[SRC_W] != size || c[SRC_H] != size ||
        !signed_value_valid(c[CRTC_X]) || !signed_value_valid(c[CRTC_Y]) ||
        !signed_value_valid(c[HOTSPOT_X]) || !signed_value_valid(c[HOTSPOT_Y])) return -EINVAL;
    drm_framebuffer_t *framebuffer = framebuffer_find((uint32_t)c[FB_ID]);
    if (!framebuffer) return -ENOENT;
    if (framebuffer->pixel_format != DRM_FORMAT_ARGB8888 || framebuffer->width != DRM_CURSOR_SIZE ||
        framebuffer->height != DRM_CURSOR_SIZE || !cursor_image_valid(framebuffer->object)) return -EINVAL;
    return 0;
}

/* Like Linux virtio-gpu: a new framebuffer or hotspot uploads the image, anything else only moves it. */
static int64_t cursor_plan(unsigned output, const kms_state_t *state, const kms_state_t *current, kms_plan_t *plan) {
    const uint64_t *c = state->cursor, *before = current->cursor;
    if (c[FB_ID] && !state->value[ACTIVE]) return -EINVAL;
    if (values_equal(c, before)) return 0;
    if (!c[FB_ID]) {
        if (c[CRTC_ID]) return -EINVAL;
        plan->cursor = CURSOR_HIDE;
        return 0;
    }
    int64_t result = cursor_geometry_check(output, c);
    if (result) return result;
    int same_image = c[FB_ID] == before[FB_ID] && c[HOTSPOT_X] == before[HOTSPOT_X] && c[HOTSPOT_Y] == before[HOTSPOT_Y];
    plan->cursor = same_image ? CURSOR_MOVE : CURSOR_SET;
    plan->cursor_framebuffer_id = (uint32_t)c[FB_ID];
    plan->cursor_x = (int32_t)c[CRTC_X];
    plan->cursor_y = (int32_t)c[CRTC_Y];
    plan->hotspot_x = (int32_t)c[HOTSPOT_X];
    plan->hotspot_y = (int32_t)c[HOTSPOT_Y];
    return 0;
}

/* Called with mode_lock held: what the output must do to reach state, checked against its current state. */
static int64_t output_plan(const commit_request_t *request, const kms_state_t *state, kms_plan_t *plan) {
    kms_state_t current;
    state_snapshot(request->output, &current);
    *plan = (kms_plan_t){ .submitter = request->file, .primary = PRIMARY_KEEP, .overlay = OVERLAY_KEEP, .cursor = CURSOR_KEEP };
    int64_t result = primary_plan(request, state, &current, plan);
    if (!result) result = overlay_plan(request->output, state, &current, plan);
    if (!result) result = cursor_plan(request->output, state, &current, plan);
    return result;
}

/* ── Atomic transactions over one or more outputs ───────────────────────── */

typedef struct {
    unsigned output;
    kms_state_t state;      /* requested */
    kms_state_t previous;   /* before the commit, for rolling back a failed blocking commit */
    kms_plan_t plan;
} output_change_t;

typedef struct {
    drm_file_t *file;
    uint32_t flags;
    uint64_t cookie;
    unsigned count;
    int8_t positions[OUTPUT_LIMIT];   /* index into changes, -1 = output untouched */
    output_change_t changes[];
} kms_transaction_t;

static kms_transaction_t *transaction_allocate(drm_file_t *file, uint32_t flags, uint64_t cookie, unsigned outputs) {
    kms_transaction_t *transaction = kmalloc(sizeof(*transaction) + outputs * sizeof(output_change_t));
    if (!transaction) return NULL;
    *transaction = (kms_transaction_t){ .file = file, .flags = flags, .cookie = cookie };
    for (unsigned output = 0; output < OUTPUT_LIMIT; output++) transaction->positions[output] = -1;
    return transaction;
}

/* Called with mode_lock held: the output joins the transaction with a snapshot of its current state. */
static kms_state_t *transaction_state(kms_transaction_t *transaction, unsigned output) {
    if (transaction->positions[output] < 0) {
        output_change_t *change = &transaction->changes[transaction->count];
        transaction->positions[output] = (int8_t)transaction->count++;
        change->output = output;
        state_snapshot(output, &change->state);
        change->previous = change->state;
    }
    return &transaction->changes[transaction->positions[output]].state;
}

static commit_request_t transaction_request(const kms_transaction_t *transaction, unsigned output) {
    return (commit_request_t){ output, transaction->file, transaction->flags, transaction->cookie };
}

/* Best effort: a device that refused one output gets the others back to where they were. */
static void transaction_roll_back(kms_transaction_t *transaction, unsigned applied) {
    while (applied--) {
        output_change_t *change = &transaction->changes[applied];
        commit_request_t request = { change->output, transaction->file, DRM_MODE_ATOMIC_ALLOW_MODESET, 0 };
        kms_plan_t plan;
        if (output_plan(&request, &change->previous, &plan) || plan_apply(change->output, &plan))
            serial_puts("[DRM] a failed commit could not be rolled back\n");
    }
}

static int64_t transaction_apply(kms_transaction_t *transaction) {
    for (unsigned index = 0; index < transaction->count; index++) {
        int64_t result = plan_apply(transaction->changes[index].output, &transaction->changes[index].plan);
        if (!result) continue;
        transaction_roll_back(transaction, index);
        return result;
    }
    if (transaction->flags & DRM_MODE_PAGE_FLIP_EVENT)
        for (unsigned index = 0; index < transaction->count; index++)
            vblank_event_send(transaction->changes[index].output, transaction->file, DRM_EVENT_FLIP_COMPLETE, transaction->cookie);
    return 0;
}

/* Called with mode_lock held. Like Linux atomic commits: every output is checked before any is touched. */
static int64_t transaction_commit(kms_transaction_t *transaction) {
    uint32_t flags = transaction->flags;
    int test = (flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
    for (unsigned index = 0; index < transaction->count; index++)
        if (!test && commit_pending(transaction->changes[index].output)) return -EBUSY;
    for (unsigned index = 0; index < transaction->count; index++) {
        output_change_t *change = &transaction->changes[index];
        commit_request_t request = transaction_request(transaction, change->output);
        int64_t result = output_plan(&request, &change->state, &change->plan);
        if (result) return result;
    }
    if (test) return 0;
    if ((flags & DRM_MODE_PAGE_FLIP_EVENT) && !drm_event_space_available(transaction->file, transaction->count))
        return -ENOMEM;
    if (!(flags & DRM_MODE_ATOMIC_NONBLOCK)) return transaction_apply(transaction);
    if (!worker_start()) return -ENOMEM;
    for (unsigned index = 0; index < transaction->count; index++) {
        commit_request_t request = transaction_request(transaction, transaction->changes[index].output);
        commit_queue(&request, &transaction->changes[index].plan);
    }
    return 0;
}

int64_t drm_mode_setplane(drm_file_t *file, void *data) {
    struct drm_mode_set_plane *request = data;
    uint32_t kind = request->plane_id % OUTPUT_STRIDE;
    if (object_type(file, request->plane_id) != DRM_MODE_OBJECT_PLANE) return -ENOENT;
    if (request->flags || (kind == DRM_PLANE_ID && (!request->fb_id || request->crtc_x || request->crtc_y))) return -EINVAL;
    kms_transaction_t *transaction = transaction_allocate(file, 0, 0, 1);
    if (!transaction) return -ENOMEM;
    sleep_lock_acquire(&mode_lock);
    kms_state_t *state = transaction_state(transaction, output_index(request->plane_id));
    plane_values_set(state_values(state, request->plane_id), request);
    int64_t result = transaction_commit(transaction);
    sleep_lock_release(&mode_lock);
    kfree(transaction);
    return result;
}

/* Connector, CRTC and three planes per output; a commit touches a few dozen properties at most. */
#define ATOMIC_OBJECT_LIMIT (5 * OUTPUT_LIMIT)
#define ATOMIC_CHANGE_LIMIT 256

typedef struct {
    uint32_t ids[ATOMIC_OBJECT_LIMIT], counts[ATOMIC_OBJECT_LIMIT];
    uint32_t properties[ATOMIC_CHANGE_LIMIT];
    uint64_t values[ATOMIC_CHANGE_LIMIT];
    uint32_t object_count, change_count;
    unsigned output_count;
} atomic_arrays_t;

/* Objects are checked in O(n): a bit per object kind and output finds duplicates and counts outputs. */
static int64_t atomic_objects_check(const drm_file_t *file, atomic_arrays_t *arrays) {
    uint16_t seen[OUTPUT_LIMIT] = { 0 };
    for (unsigned index = 0; index < arrays->object_count; index++) {
        uint32_t id = arrays->ids[index], kind = id % OUTPUT_STRIDE;
        if (!object_type(file, id)) return -ENOENT;
        unsigned output = output_index(id);
        if (seen[output] & (1U << kind)) return -EINVAL;
        if (!seen[output]) arrays->output_count++;
        seen[output] |= (uint16_t)(1U << kind);
        if (arrays->counts[index] > ATOMIC_CHANGE_LIMIT - arrays->change_count) return -EINVAL;
        arrays->change_count += arrays->counts[index];
    }
    return 0;
}

/* Snapshot the bounded user arrays before taking mode_lock. Never reread a count from userspace. */
static int64_t atomic_arrays_read(const drm_file_t *file, const struct drm_mode_atomic *request, atomic_arrays_t *arrays) {
    arrays->object_count = request->count_objs;
    if (arrays->object_count > ATOMIC_OBJECT_LIMIT) return -EINVAL;
    if (copy_from_user(arrays->ids, request->objs_ptr, arrays->object_count * sizeof(uint32_t)) < 0 ||
        copy_from_user(arrays->counts, request->count_props_ptr, arrays->object_count * sizeof(uint32_t)) < 0)
        return -EFAULT;
    int64_t result = atomic_objects_check(file, arrays);
    if (result) return result;
    if (copy_from_user(arrays->properties, request->props_ptr, arrays->change_count * sizeof(uint32_t)) < 0 ||
        copy_from_user(arrays->values, request->prop_values_ptr, arrays->change_count * sizeof(uint64_t)) < 0)
        return -EFAULT;
    return 0;
}

/* Writes one property change into the transaction; the object was checked by atomic_objects_check. */
static int state_change(kms_transaction_t *transaction, uint32_t object, uint32_t property, uint64_t value) {
    unsigned index = property - PROPERTY_BASE;
    if (index >= PROPERTY_COUNT || index == PLANE_TYPE || !property_attached(object, index)) return 0;
    kms_state_t *state = transaction_state(transaction, output_index(object));
    if (object % OUTPUT_STRIDE == DRM_CONNECTOR_ID) state->connector_crtc = value;
    else state_values(state, object)[index] = value;
    return 1;
}

/* Called with mode_lock held. */
static int64_t atomic_commit_locked(kms_transaction_t *transaction, const atomic_arrays_t *arrays) {
    unsigned offset = 0;
    for (unsigned object = 0; object < arrays->object_count; object++)
        for (unsigned change = 0; change < arrays->counts[object]; change++, offset++)
            if (!state_change(transaction, arrays->ids[object], arrays->properties[offset], arrays->values[offset]))
                return -EINVAL;
    return transaction_commit(transaction);
}

int64_t drm_mode_atomic(drm_file_t *file, void *data) {
    struct drm_mode_atomic *request = data;
    uint32_t flags = request->flags;
    int event = (flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    if (!file->atomic_modeset || request->reserved ||
        (flags & ~(DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET |
                   DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT)) ||
        ((flags & DRM_MODE_ATOMIC_TEST_ONLY) && event)) return -EINVAL;
    atomic_arrays_t *arrays = kmalloc(sizeof(*arrays));
    if (!arrays) return -ENOMEM;
    *arrays = (atomic_arrays_t){ .object_count = 0 };
    int64_t result = atomic_arrays_read(file, request, arrays);
    kms_transaction_t *transaction = NULL;
    if (!result && !arrays->change_count) result = event ? -EINVAL : 0;
    else if (!result && !(transaction = transaction_allocate(file, flags, request->user_data, arrays->output_count)))
        result = -ENOMEM;
    if (transaction) {
        sleep_lock_acquire(&mode_lock);
        result = atomic_commit_locked(transaction, arrays);
        sleep_lock_release(&mode_lock);
        kfree(transaction);
    }
    kfree(arrays);
    return result;
}
