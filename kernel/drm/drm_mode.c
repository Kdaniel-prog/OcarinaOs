/* kernel/drm/drm_mode.c — KMS: CRTCs, connectors, planes, display events and framebuffers. See docs/drivers/graphics.md */
#include "drm_private.h"
#include "drivers/gpu/fb.h"
#include "mm/heap.h"
#include "mm/vmm.h"
#define DRM_OVERLAY_ID 7
#include "mm/user_memory.h"
#include "core/kernel_services.h"
#include "platform/system_timer.h"
#include "platform/serial.h"

#define DRM_CRTC_ID               1
#define DRM_ENCODER_ID            2
#define DRM_CONNECTOR_ID          3
#define DRM_CONNECTOR_TYPE_ID     1
#define DRM_CONNECTOR_COUNT       1
#define DRM_PLANE_ID              4
#define DRM_FIRST_MODE_ID         5
#define DRM_FIRST_FRAMEBUFFER_ID  16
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
static int commit_pending(void);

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
    drm_file_t *cursor_owner;
    struct drm_mode_cursor2 cursor;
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
static int pixels_copy(drm_framebuffer_t *dst, uint32_t dx, uint32_t dy, const drm_framebuffer_t *src,
                       uint32_t sx, uint32_t sy, uint32_t width, uint32_t height) {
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
    if (!pixels_copy(shadow, 0, 0, base, x, y, shadow->width, shadow->height) ||
        !pixels_copy(shadow, (uint32_t)p->crtc_x, (uint32_t)p->crtc_y, framebuffer_find(p->fb_id),
                     p->src_x >> 16, p->src_y >> 16, p->crtc_w, p->crtc_h)) return -EINVAL;
    drm_rectangle_t area = {0, 0, shadow->width, shadow->height};
    if (!program_output(output, shadow->resource_id, &area)) return -EIO;
    return framebuffer_flush(shadow, &area);
}

static void overlay_release(unsigned output) {
    gem_object_t *object = heads[output].shadow.object;
    heads[output].shadow = (drm_framebuffer_t){0};
    heads[output].overlay = (struct drm_mode_set_plane){0};
    if (object) gem_object_release(object);
}

static int64_t overlay_disable(unsigned output) {
    if (!heads[output].shadow.object) return 0;
    drm_framebuffer_t *base = framebuffer_find(heads[output].framebuffer_id);
    drm_rectangle_t area = {heads[output].x, heads[output].y, heads[output].mode.hdisplay, heads[output].mode.vdisplay};
    if (!base || !program_output(output, base->resource_id, &area)) return -EIO;
    overlay_release(output);
    return framebuffer_flush(base, &area);
}

static int64_t overlay_set(unsigned output, drm_file_t *file, const struct drm_mode_set_plane *p) {
    if (commit_pending()) return -EBUSY;
    if (p->flags) return -EINVAL;
    if (!p->fb_id) return overlay_disable(output);
    if (!heads[output].enabled || p->crtc_id != output_id(output, DRM_CRTC_ID)) return -EINVAL;
    drm_framebuffer_t *source = framebuffer_find(p->fb_id);
    drm_framebuffer_t *base = framebuffer_find(heads[output].framebuffer_id);
    if (!source || !base) return -ENOENT;
    unsigned width = heads[output].mode.hdisplay, height = heads[output].mode.vdisplay;
    if (source->pixel_format != DRM_FORMAT_XRGB8888 || !source->object || source->host_owns_contents ||
        !base->object || base->host_owns_contents || !p->crtc_w || !p->crtc_h ||
        p->crtc_x < 0 || p->crtc_y < 0 || (uint64_t)p->crtc_x + p->crtc_w > width ||
        (uint64_t)p->crtc_y + p->crtc_h > height || ((p->src_x | p->src_y) & 65535U) ||
        p->src_w != p->crtc_w * 65536U || p->src_h != p->crtc_h * 65536U ||
        (p->src_x >> 16) + p->crtc_w > source->width || (p->src_y >> 16) + p->crtc_h > source->height)
        return -EINVAL;
    drm_framebuffer_t *shadow = &heads[output].shadow;
    if (!shadow->object) {
        gem_object_t *object;
        int64_t error = gem_object_create(file, (uint64_t)width * height * 4, 1, &object);
        if (error) return error;
        object->pitch = width * 4;
        if (!drm_device.driver->display_only) {
            object->host_resource_created = drm_device.driver->dumb_create(object, width, height);
            if (!object->host_resource_created || !drm_device.driver->object_backing_attach(object)) {
                gem_object_release(object);
                return -EIO;
            }
        }
        *shadow = (drm_framebuffer_t){ .object = object, .owner = file, .width = width, .height = height,
            .pitch = object->pitch, .resource_id = object->resource_id, .pixel_format = DRM_FORMAT_XRGB8888 };
    }
    struct drm_mode_set_plane previous = heads[output].overlay;
    heads[output].overlay = *p;
    int64_t result = compose(output, base, heads[output].x, heads[output].y);
    if (result) {
        heads[output].overlay = previous;
        if (previous.fb_id) compose(output, base, heads[output].x, heads[output].y);
        else if (overlay_disable(output)) overlay_release(output);
    }
    return result;
}

static int64_t scanout_set(unsigned output, const drm_framebuffer_t *framebuffer, uint32_t x, uint32_t y, const struct drm_mode_modeinfo *mode) {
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
    heads[output].framebuffer_id = framebuffer->id;
    heads[output].x = x;
    heads[output].y = y;
    if (&heads[output].mode != mode) drm_copy(&heads[output].mode, mode, sizeof(*mode));
    return 0;
}

static int64_t scanout_disable(unsigned output) {
    drm_rectangle_t none = { 0, 0, 0, 0 };
    if (!program_output(output, 0, &none)) return -EIO;
    overlay_release(output);
    heads[output].enabled = 0;
    return 0;
}

static int viewport_fits(const drm_framebuffer_t *framebuffer, uint32_t x, uint32_t y, const struct drm_mode_modeinfo *mode) {
    return (uint64_t)x + mode->hdisplay <= framebuffer->width && (uint64_t)y + mode->vdisplay <= framebuffer->height;
}

/* Called with mode_lock held. */
static void framebuffer_remove(drm_framebuffer_t *framebuffer) {
    for (unsigned i = 0; i < output_count; i++)
        if (heads[i].overlay.fb_id == framebuffer->id && overlay_disable(i)) overlay_release(i);
    id_table_remove(&framebuffers, framebuffer->id);
    for (unsigned output = 0; output < output_count; output++) if (heads[output].enabled && heads[output].framebuffer_id == framebuffer->id) {
        if (scanout_disable(output)) overlay_release(output);
        heads[output].enabled = 0; /* The framebuffer is being freed even if hardware failed. */
    }
    gem_object_release(framebuffer->object);
    kfree(framebuffer);
}

/* At most one primary and one overlay per head can outlive their file after CLOSEFB. */
static drm_framebuffer_t *retired[2 * OUTPUT_LIMIT];
static unsigned retired_count;

static int framebuffer_visible(uint32_t id) {
    for (unsigned i = 0; i < output_count; i++)
        if ((heads[i].enabled && heads[i].framebuffer_id == id) || heads[i].overlay.fb_id == id) return 1;
    return 0;
}

static void mode_unlock(void) {
    if (!commit_pending()) {
        for (unsigned i = 0; i < retired_count;) {
            drm_framebuffer_t *fb = retired[i];
            if (framebuffer_visible(fb->id)) { i++; continue; }
            retired[i] = retired[--retired_count];
            framebuffer_remove(fb);
        }
    }
    sleep_lock_release(&mode_lock);
}

int64_t drm_mode_closefb(drm_file_t *file, void *data) {
    struct drm_mode_closefb *request = data;
    if (request->pad) return -EINVAL;
    sleep_lock_acquire(&mode_lock);
    drm_framebuffer_t *fb = framebuffer_find(request->fb_id);
    int64_t result = -ENOENT;
    if (fb && fb->owner == file) {
        result = 0;
        if (commit_pending()) result = -EBUSY;
        else if (!framebuffer_visible(fb->id)) framebuffer_remove(fb);
        else if (retired_count >= 2 * OUTPUT_LIMIT) result = -EBUSY;
        else {
            fb->owner = NULL;
            retired[retired_count++] = fb;
        }
    }
    mode_unlock();
    return result;
}

/* Like Linux fbdev restore on last close: the boot framebuffer comes back. */
void drm_mode_file_release(drm_file_t *file) {
    unsigned output = 0;
    sleep_lock_acquire(&mode_lock);
    cancel_vblank(file);
    for (unsigned i = 0; i < output_count; i++) {
        if (heads[i].shadow.owner == file && overlay_disable(i)) overlay_release(i);
        if (heads[i].cursor_owner != file) continue;
        struct drm_mode_cursor2 hide = { .flags = DRM_MODE_CURSOR_BO };
        drm_device.driver->cursor(i, NULL, &hide);
        heads[i].cursor_owner = NULL;
    }
    for (unsigned i = 0; i < MODE_BLOB_LIMIT; i++)
        if (mode_blobs[i].owner == file) mode_blobs[i].owner = NULL;
    uint32_t id = DRM_FIRST_FRAMEBUFFER_ID;
    drm_framebuffer_t *framebuffer;
    while ((framebuffer = id_table_next(&framebuffers, &id))) {
        if (framebuffer->owner == file) framebuffer_remove(framebuffer);
        id++;
    }
    if (!file->render_node && file->was_master && !drm_device.master && !heads[output].enabled &&
        heads[output].mode_count && !commit_pending()) scanout_set(output, &firmware_framebuffer, 0, 0, &heads[output].modes[firmware_mode_index]);
    mode_unlock();
}

void drm_mode_initialize(void) {
    unsigned output = 0;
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
    firmware->resource_id = drm_device.driver->firmware_resource_id;
    firmware->width = firmware_width;
    firmware->height = firmware_height;
    firmware->pitch = (uint32_t)fb_get_pitch();
    firmware->pixel_format = DRM_FORMAT_XRGB8888;
    heads[output].enabled = 1;
    heads[output].framebuffer_id = firmware->id;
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

/* Lists the caller's own framebuffers, like Linux (file_priv->fbs); looked up again per id since a store can sleep. */
int64_t drm_mode_getresources(drm_file_t *file, void *data) {
    struct drm_mode_card_res *resources = data;
    uint32_t count = 0;
    uint32_t id = DRM_FIRST_FRAMEBUFFER_ID;
    drm_framebuffer_t *framebuffer;
    for (; (framebuffer = id_table_next(&framebuffers, &id)); id++) {
        if (framebuffer->owner != file) continue;
        if (id_store(resources->fb_id_ptr, resources->count_fbs, count++, id)) return -EFAULT;
    }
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
    mode_unlock();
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
    encoder->crtc_id = heads[output].enabled ? output_id(output, DRM_CRTC_ID) : 0;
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
    mode_unlock();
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
    return scanout_set(output, framebuffer, request->x, request->y, mode);
}

int64_t drm_mode_setcrtc(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_crtc *request = data;
    if (!valid_id(request->crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(request->crtc_id);
    sleep_lock_acquire(&mode_lock);
    int64_t result = commit_pending() ? -EBUSY : crtc_set_locked(output, request);
    mode_unlock();
    return result;
}

static void flip_event_queue(unsigned output, drm_file_t *file, uint64_t user_data) {
    uint64_t now = drm_monotonic_microseconds();
    struct drm_event_vblank event = {
        .base = { DRM_EVENT_FLIP_COMPLETE, sizeof(struct drm_event_vblank) },
        .user_data = user_data,
        .tv_sec = (uint32_t)(now / MICROSECONDS_PER_SECOND),
        .tv_usec = (uint32_t)(now % MICROSECONDS_PER_SECOND),
        .sequence = (uint32_t)(now * MODE_REFRESH_HERTZ / MICROSECONDS_PER_SECOND),
        .crtc_id = output_id(output, DRM_CRTC_ID),
    };
    drm_event_queue(file, &event);
}

/* One serialized display worker. Pending commits pin the submitting file and the
 * framebuffer owner. RMFB cannot recycle an ID before presentation. */
static wait_queue_t display_wait = WAIT_QUEUE_INITIALIZER;
static struct {
    drm_file_t *file, *owner;
    unsigned output;
    uint32_t fb_id, x, y;
    struct drm_mode_modeinfo mode;
    int event;
    uint64_t cookie;
} pending;

static uint32_t frame_sequence(void) {
    return (uint32_t)(drm_monotonic_microseconds() * MODE_REFRESH_HERTZ / MICROSECONDS_PER_SECOND);
}

static int commit_pending(void) { return pending.file != NULL; }

static int worker_start(void) {
    if (!worker_started) worker_started = kernel_thread_start(display_worker) != NULL;
    return worker_started;
}

static int64_t commit_queue(unsigned output, drm_file_t *file, drm_framebuffer_t *fb, uint32_t x, uint32_t y,
                            const struct drm_mode_modeinfo *mode, int event, uint64_t cookie) {
    if (!worker_start()) return -ENOMEM;
    if (commit_pending()) return -EBUSY;
    pending.output = output;
    pending.fb_id = fb ? fb->id : 0;
    pending.owner = fb ? fb->owner : NULL;
    if (pending.owner) pending.owner->active_count++;
    pending.x = x;
    pending.y = y;
    if (mode) pending.mode = *mode;
    pending.event = event;
    pending.cookie = cookie;
    file->active_count++;
    if (event) file->reserved_events++;
    pending.file = file;
    wait_queue_wake_all(&display_wait);
    return 0;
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
        } else if (heads[i].enabled) scanout_disable(i);
        if (!i && heads[i].mode_count && (displays[i].width != firmware_framebuffer.width ||
            displays[i].height != firmware_framebuffer.height)) {
            mode_build(&heads[i].modes[1], firmware_framebuffer.width, firmware_framebuffer.height, 0);
            heads[i].mode_count = 2;
            firmware_mode_index = 1;
        } else if (!i) firmware_mode_index = 0;
    }
    return 1;
}

#define VBLANK_SLOTS 32
static struct {
    drm_file_t *file;
    unsigned output;
    uint32_t target;
    uint64_t cookie;
} vblank_events[VBLANK_SLOTS];
static unsigned vblank_count;

static int display_ready(void *unused) {
    (void)unused;
    return commit_pending() || vblank_count;
}

static void vblank_deliver(unsigned output, drm_file_t *file, uint64_t cookie) {
    uint64_t now = drm_monotonic_microseconds();
    struct drm_event_vblank event = {
        .base = { DRM_EVENT_VBLANK, sizeof(struct drm_event_vblank) },
        .user_data = cookie, .sequence = frame_sequence(), .crtc_id = output_id(output, DRM_CRTC_ID),
        .tv_sec = (uint32_t)(now / MICROSECONDS_PER_SECOND),
        .tv_usec = (uint32_t)(now % MICROSECONDS_PER_SECOND)
    };
    drm_event_queue(file, &event);
}

static void cancel_vblank(drm_file_t *file) {
    for (unsigned i = 0; i < VBLANK_SLOTS; i++) if (vblank_events[i].file == file) {
        vblank_events[i].file = NULL;
        vblank_count--;
        file->reserved_events--;
    }
}

static void display_worker(void) {
    uint64_t probe = tick_count + SYSTEM_TIMER_TICKS_PER_SECOND / 4;
    for (;;) {
        wait_queue_wait_timeout(&display_wait, display_ready, NULL, drm_device.driver->outputs ? probe : 0);
        if (display_ready(NULL)) {
            uint32_t frame = frame_sequence();
            while (frame_sequence() == frame) sched_sleep_until(tick_count + 1);
        }
        sleep_lock_acquire(&mode_lock);
        drm_file_t *file = pending.file, *owner = pending.owner;
        if (file) {
            unsigned output = pending.output;
            drm_framebuffer_t *fb = framebuffer_find(pending.fb_id);
            int64_t result = !pending.fb_id ? scanout_disable(output) :
                fb ? scanout_set(output, fb, pending.x, pending.y, &pending.mode) : -ENOENT;
            if (result) serial_puts("[DRM] asynchronous scanout failed\n");
            if (pending.event) {
                file->reserved_events--;
                flip_event_queue(output, file, pending.cookie);
            }
            pending.file = pending.owner = NULL;
            wait_queue_wake_all(&display_wait);
        }
        for (unsigned i = 0; i < VBLANK_SLOTS; i++) {
            drm_file_t *listener = vblank_events[i].file;
            if (!listener || (int32_t)(frame_sequence() - vblank_events[i].target) < 0) continue;
            vblank_events[i].file = NULL;
            listener->reserved_events--;
            vblank_count--;
            vblank_deliver(vblank_events[i].output, listener, vblank_events[i].cookie);
        }
        int changed = 0;
        if (tick_count >= probe) {
            changed = refresh_outputs();
            probe = tick_count + SYSTEM_TIMER_TICKS_PER_SECOND / 4;
        }
        mode_unlock();
        if (changed) drm_hotplug_notify();
        if (owner) drm_file_deactivate(owner);
        if (file) drm_file_deactivate(file);
    }
}

/* Neither existing backend exposes a physical retrace interrupt. Use the advertised 60 Hz clock. */
int64_t drm_wait_vblank(drm_file_t *file, void *data) {
    union drm_wait_vblank *wait = data;
    uint32_t type = wait->request.type;
    unsigned output = (type >> 1) & 31U;
    if (type & 0x20000000U) output = 1;
    if (output >= output_count || (type & ~(0x2000003fU | DRM_VBLANK_EVENT | DRM_VBLANK_NEXTONMISS))) return -EINVAL;
    if (!heads[output].enabled) return -EINVAL;
    uint32_t now = frame_sequence(), target = wait->request.sequence;
    if (type & DRM_VBLANK_RELATIVE) target += now;
    if ((type & DRM_VBLANK_NEXTONMISS) && (int32_t)(target - now) <= 0) target = now + 1;
    if (type & DRM_VBLANK_EVENT) {
        sleep_lock_acquire(&mode_lock);
        int64_t result = -ENOMEM;
        if (drm_event_space_available(file) && worker_start()) {
            for (unsigned i = 0; i < VBLANK_SLOTS; i++) {
                if (vblank_events[i].file) continue;
                vblank_events[i].output = output;
                vblank_events[i].target = target;
                vblank_events[i].cookie = wait->request.signal;
                vblank_events[i].file = file;
                file->reserved_events++;
                vblank_count++;
                wait_queue_wake_all(&display_wait);
                result = 0;
                break;
            }
        }
        mode_unlock();
        return result;
    }
    uint64_t deadline = tick_count + 3 * SYSTEM_TIMER_TICKS_PER_SECOND;
    while ((int32_t)(target - frame_sequence()) > 0) {
        if (tick_count >= deadline) return -EBUSY;
        if (!heads[output].enabled) return -EINVAL;
        sched_sleep_until(tick_count + 1);
    }
    uint64_t timestamp = drm_monotonic_microseconds();
    wait->reply.sequence = frame_sequence();
    wait->reply.tval_sec = (int64_t)(timestamp / MICROSECONDS_PER_SECOND);
    wait->reply.tval_usec = (int64_t)(timestamp % MICROSECONDS_PER_SECOND);
    return 0;
}

int64_t drm_mode_cursor(drm_file_t *file, void *data) {
    struct drm_mode_cursor2 request = *(struct drm_mode_cursor2 *)data;
    if (!drm_device.driver->cursor) return -EOPNOTSUPP;
    if (!valid_id(request.crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(request.crtc_id);
    if (!request.flags || (request.flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE))) return -EINVAL;
    gem_object_t *image = NULL;
    if ((request.flags & DRM_MODE_CURSOR_BO) && request.handle) {
        if (request.width != 64 || request.height != 64 || (uint32_t)request.hot_x >= 64 ||
            (uint32_t)request.hot_y >= 64) return -EINVAL;
        image = gem_object_lookup(file, request.handle);
        if (!image) return -ENOENT;
        if (image->pitch != 256 || image->size < 16384 || !image->guest_memory.run_count) {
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
        if (request.flags & DRM_MODE_CURSOR_BO) heads[output].cursor_owner = image ? file : NULL;
    }
    mode_unlock();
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
    if (want_event && !drm_event_space_available(file)) return -ENOMEM;
    int64_t result = scanout_set(output, framebuffer, heads[output].x, heads[output].y, &heads[output].mode);
    if (!result && want_event) flip_event_queue(output, file, flip->user_data);
    return result;
}

int64_t drm_mode_page_flip(drm_file_t *file, void *data) {
    struct drm_mode_crtc_page_flip *flip = data;
    if (!valid_id(flip->crtc_id, DRM_CRTC_ID)) return -ENOENT;
    unsigned output = output_index(flip->crtc_id);
    if ((flip->flags & ~(uint32_t)DRM_MODE_PAGE_FLIP_FLAGS) || (flip->flags & DRM_MODE_PAGE_FLIP_ASYNC) || flip->reserved)
        return -EINVAL;
    sleep_lock_acquire(&mode_lock);
    int64_t result = commit_pending() ? -EBUSY : page_flip_locked(output, file, flip);
    mode_unlock();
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
    mode_unlock();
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
    if (!framebuffer || !id_table_allocate(&framebuffers, framebuffer, &framebuffer->id)) { kfree(framebuffer); return -ENOMEM; }
    framebuffer->owner = file;
    framebuffer->object = object;
    framebuffer->resource_id = object->resource_id;
    framebuffer->width = command->width;
    framebuffer->height = command->height;
    framebuffer->pitch = command->pitches[0];
    framebuffer->pixel_format = command->pixel_format;
    framebuffer->host_owns_contents = object->is_3d;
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
    if (!result && commit_pending()) result = -EBUSY;
    if (!result) framebuffer_remove(framebuffer);
    mode_unlock();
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
        result = fb->object && drm_device.master == file
            ? drm_handle_duplicate(file, fb->object, &query->handles[0]) : 0;
    }
    mode_unlock();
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

int64_t drm_mode_getplaneresources(drm_file_t *file, void *data) {
    struct drm_mode_get_plane_res *query = data;
    if (file->universal_planes) for (unsigned i = 0; i < output_count; i++)
        if (id_store(query->plane_id_ptr, query->count_planes, i, output_id(i, DRM_PLANE_ID))) return -EFAULT;
    unsigned primary_count = file->universal_planes ? output_count : 0;
    for (unsigned i = 0; i < output_count; i++)
        if (id_store(query->plane_id_ptr, query->count_planes, primary_count + i, output_id(i, DRM_OVERLAY_ID))) return -EFAULT;
    query->count_planes = primary_count + output_count;
    return 0;
}

int64_t drm_mode_getplane(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_get_plane *query = data;
    int overlay = valid_id(query->plane_id, DRM_OVERLAY_ID);
    if (!overlay && !valid_id(query->plane_id, DRM_PLANE_ID)) return -ENOENT;
    unsigned output = output_index(query->plane_id);
    unsigned count = overlay ? 1 : sizeof(formats) / sizeof(formats[0]);
    if (query->count_format_types >= count && copy_to_user(query->format_type_ptr, formats, count * sizeof(*formats)) < 0)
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
    mode_unlock();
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
    mode_unlock();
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
    mode_unlock();
    return result;
}

int64_t drm_mode_getpropblob(drm_file_t *file, void *data) {
    (void)file;
    struct drm_mode_get_blob *query = data;
    struct drm_mode_modeinfo mode;
    sleep_lock_acquire(&mode_lock);
    const struct drm_mode_modeinfo *blob = blob_lookup(query->blob_id);
    if (blob) mode = *blob;
    mode_unlock();
    if (!blob) return -ENOENT;
    if (query->length == sizeof(mode) && copy_to_user(query->data, &mode, sizeof(mode)) < 0) return -EFAULT;
    query->length = sizeof(mode);
    return 0;
}

enum property_index {
    PLANE_TYPE, FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H,
    CRTC_X, CRTC_Y, CRTC_W, CRTC_H, ACTIVE, MODE_ID, PROPERTY_COUNT
};
#define PROPERTY_BASE 0x40000000U
#define FIXED_ONE 65536U
#define PRIMARY_PLANE 1U
#define DRM_MODE_OBJECT_FB 0xfbfbfbfbU
static const struct {
    char name[32];
    uint32_t kind, count;
    uint64_t values[2];
} properties[PROPERTY_COUNT] = {
    [PLANE_TYPE] = { "type", DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE, 2, { 0, PRIMARY_PLANE } },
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
    if (index == PLANE_TYPE && query->count_enum_blobs >= 2) {
        struct drm_mode_property_enum types[] = { {0, "Overlay"}, {PRIMARY_PLANE, "Primary"} };
        if (copy_to_user(query->enum_blob_ptr, types, sizeof(types)) < 0) return -EFAULT;
    }
    query->count_enum_blobs = index == PLANE_TYPE ? 2 : 0;
    return 0;
}

typedef struct {
    uint64_t value[PROPERTY_COUNT];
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

static void state_snapshot(unsigned output, kms_state_t *state) {
    *state = (kms_state_t){ .value = { [PLANE_TYPE] = PRIMARY_PLANE } };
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

static uint32_t object_type(uint32_t id) {
    if (output_index(id) >= output_count) return 0;
    id %= OUTPUT_STRIDE;
    if (id == DRM_CRTC_ID) return DRM_MODE_OBJECT_CRTC;
    if (id == DRM_CONNECTOR_ID) return DRM_MODE_OBJECT_CONNECTOR;
    if (id == DRM_PLANE_ID || id == DRM_OVERLAY_ID) return DRM_MODE_OBJECT_PLANE;
    return 0;
}

static int property_attached(uint32_t id, unsigned index) {
    id %= OUTPUT_STRIDE;
    if (id == DRM_OVERLAY_ID) return index == PLANE_TYPE;
    if (id == DRM_PLANE_ID) return index <= CRTC_H;
    if (id == DRM_CRTC_ID) return index == ACTIVE || index == MODE_ID;
    return id == DRM_CONNECTOR_ID && index == CRTC_ID;
}

static int64_t object_properties(drm_file_t *file, struct drm_mode_obj_get_properties *request) {
    if (!object_type(request->obj_id) || (request->obj_type && request->obj_type != object_type(request->obj_id)))
        return -ENOENT;
    unsigned output = output_index(request->obj_id);
    kms_state_t state;
    sleep_lock_acquire(&mode_lock);
    state_snapshot(output, &state);
    mode_unlock();
    if (request->obj_id % OUTPUT_STRIDE == DRM_OVERLAY_ID) state.value[PLANE_TYPE] = 0;
    uint32_t ids[PROPERTY_COUNT], count = 0;
    uint64_t values[PROPERTY_COUNT];
    for (unsigned i = 0; i < PROPERTY_COUNT; i++) {
        if (!property_attached(request->obj_id, i) || (!file->atomic_modeset && i != PLANE_TYPE)) continue;
        ids[count] = PROPERTY_BASE + i;
        values[count++] = request->obj_id % OUTPUT_STRIDE == DRM_CONNECTOR_ID ? state.connector_crtc : state.value[i];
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

/* No scaling, cropping beyond the buffer, fractional offsets or disconnected active outputs. */
static int64_t state_commit(unsigned output, drm_file_t *file, kms_state_t *state, uint32_t flags, uint64_t cookie) {
    uint64_t *v = state->value;
    int test = (flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
    int event = (flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    if (v[ACTIVE] > 1 || v[MODE_ID] > UINT32_MAX || v[FB_ID] > UINT32_MAX) return -EINVAL;
    if (!test && commit_pending()) return -EBUSY;
    if (!v[ACTIVE]) {
        if (v[MODE_ID] || v[FB_ID] || v[CRTC_ID] || state->connector_crtc || event) return -EINVAL;
        if (heads[output].enabled && !(flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) return -EINVAL;
        if (test || !heads[output].enabled) return 0;
        if (flags & DRM_MODE_ATOMIC_NONBLOCK) return commit_queue(output, file, NULL, 0, 0, NULL, 0, 0);
        return scanout_disable(output);
    }
    if (v[CRTC_ID] != output_id(output, DRM_CRTC_ID) || state->connector_crtc != output_id(output, DRM_CRTC_ID) || !v[FB_ID]) return -EINVAL;
    const struct drm_mode_modeinfo *mode = blob_lookup((uint32_t)v[MODE_ID]);
    if (!mode || !advertised_mode(output, mode)) return -EINVAL;
    if ((!heads[output].enabled || advertised_mode(output, mode) != advertised_mode(output, &heads[output].mode)) &&
        !(flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) return -EINVAL;
    if (v[CRTC_X] || v[CRTC_Y] || v[CRTC_W] != mode->hdisplay || v[CRTC_H] != mode->vdisplay ||
        v[SRC_W] != v[CRTC_W] * FIXED_ONE || v[SRC_H] != v[CRTC_H] * FIXED_ONE ||
        v[SRC_X] > UINT32_MAX || v[SRC_Y] > UINT32_MAX || (v[SRC_X] | v[SRC_Y]) % FIXED_ONE) return -EINVAL;
    uint32_t x = (uint32_t)(v[SRC_X] / FIXED_ONE), y = (uint32_t)(v[SRC_Y] / FIXED_ONE);
    drm_framebuffer_t *fb = framebuffer_find((uint32_t)v[FB_ID]);
    if (!fb) return -ENOENT;
    if (!viewport_fits(fb, x, y, mode)) return -ENOSPC;
    if (heads[output].shadow.object && (mode->hdisplay != heads[output].shadow.width ||
        mode->vdisplay != heads[output].shadow.height || !fb->object || fb->host_owns_contents)) return -EBUSY;
    if (test) return 0;
    if (event && !drm_event_space_available(file)) return -ENOMEM;
    if (flags & DRM_MODE_ATOMIC_NONBLOCK) return commit_queue(output, file, fb, x, y, mode, event, cookie);
    int64_t result = scanout_set(output, fb, x, y, mode);
    if (!result && event) flip_event_queue(output, file, cookie);
    return result;
}

int64_t drm_mode_setplane(drm_file_t *file, void *data) {
    struct drm_mode_set_plane *p = data;
    if (valid_id(p->plane_id, DRM_OVERLAY_ID)) {
        sleep_lock_acquire(&mode_lock);
        int64_t status = overlay_set(output_index(p->plane_id), file, p);
        mode_unlock();
        return status;
    }
    if (!valid_id(p->plane_id, DRM_PLANE_ID)) return -ENOENT;
    unsigned output = output_index(p->plane_id);
    if (p->flags || !p->fb_id || p->crtc_x || p->crtc_y) return -EINVAL;
    sleep_lock_acquire(&mode_lock);
    kms_state_t state;
    state_snapshot(output, &state);
    uint64_t *v = state.value;
    v[FB_ID] = p->fb_id;
    v[CRTC_ID] = p->crtc_id;
    v[CRTC_W] = p->crtc_w;
    v[CRTC_H] = p->crtc_h;
    v[SRC_X] = p->src_x;
    v[SRC_Y] = p->src_y;
    v[SRC_W] = p->src_w;
    v[SRC_H] = p->src_h;
    int64_t result = state_commit(output, file, &state, 0, 0);
    mode_unlock();
    return result;
}

/* Snapshot the bounded user arrays before taking mode_lock. Never reread a count from userspace. */
int64_t drm_mode_atomic(drm_file_t *file, void *data) {
    struct drm_mode_atomic *request = data;
    uint32_t flags = request->flags;
    if (!file->atomic_modeset || request->reserved ||
        (flags & ~(DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET |
                   DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT)) ||
        ((flags & DRM_MODE_ATOMIC_TEST_ONLY) && (flags & DRM_MODE_PAGE_FLIP_EVENT))) return -EINVAL;
    enum { OBJECTS = 3, CHANGES = PROPERTY_COUNT + 1 };
    uint32_t ids[OBJECTS], counts[OBJECTS], props[CHANGES];
    uint64_t values[CHANGES];
    uint32_t n = request->count_objs, total = 0;

    if (n > OBJECTS) return -EINVAL;
    if (!n) return flags & DRM_MODE_PAGE_FLIP_EVENT ? -EINVAL : 0;
    if (copy_from_user(ids, request->objs_ptr, n * sizeof(*ids)) < 0 ||
        copy_from_user(counts, request->count_props_ptr, n * sizeof(*counts)) < 0) return -EFAULT;
    unsigned output = output_index(ids[0]);
    for (unsigned i = 0; i < n; i++) {
        if (output_index(ids[i]) != output) return -EOPNOTSUPP;
        if (!object_type(ids[i])) return -ENOENT;
        for (unsigned j = 0; j < i; j++) if (ids[j] == ids[i]) return -EINVAL;
        if (counts[i] > CHANGES - total) return -EINVAL;
        total += counts[i];
    }
    if (!total) return flags & DRM_MODE_PAGE_FLIP_EVENT ? -EINVAL : 0;
    if (copy_from_user(props, request->props_ptr, total * sizeof(*props)) < 0 ||
        copy_from_user(values, request->prop_values_ptr, total * sizeof(*values)) < 0) return -EFAULT;
    sleep_lock_acquire(&mode_lock);
    kms_state_t state;
    state_snapshot(output, &state);
    unsigned offset = 0;
    int64_t result = -EINVAL;
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = 0; j < counts[i]; j++, offset++) {
            unsigned index = props[offset] - PROPERTY_BASE;
            if (index >= PROPERTY_COUNT || index == PLANE_TYPE || !property_attached(ids[i], index)) goto done;
            if (ids[i] % OUTPUT_STRIDE == DRM_CONNECTOR_ID) state.connector_crtc = values[offset];
            else state.value[index] = values[offset];
        }
    }
    result = state_commit(output, file, &state, flags, request->user_data);
done:
    mode_unlock();
    return result;
}
