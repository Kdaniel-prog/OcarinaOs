/* kernel/drm/drm_mode.c — KMS: one CRTC, encoder and connector on virtio-gpu scanout 0, dumb buffers, framebuffers. See docs/drivers/graphics.md */
#include "drm_private.h"
#include "display/virtio_gpu.h"
#include "display/fb.h"
#include "mm/heap.h"
#include "mm/user_memory.h"

#define DRM_CRTC_ID               1
#define DRM_ENCODER_ID            2
#define DRM_CONNECTOR_ID          3
#define DRM_CONNECTOR_TYPE_ID     1
#define DRM_CONNECTOR_COUNT       1
#define DRM_FIRST_FRAMEBUFFER_ID  16
#define DRM_FRAMEBUFFER_MAX       16
#define DRM_FIRMWARE_FRAMEBUFFER  0      /* slot of the boot framebuffer, never removed */
#define DRM_MODE_MAX              2
#define DRM_SCANOUT_ID            0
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

typedef struct {
    uint32_t id;                  /* 0: free slot */
    drm_client_t *owner;          /* NULL for the firmware framebuffer */
    gem_object_t *object;         /* NULL for the firmware framebuffer */
    uint32_t resource_id;
    uint32_t width, height, pitch, pixel_format;
    int host_owns_contents;       /* virgl resource: flush only, no guest-to-host copy */
} drm_framebuffer_t;

static drm_framebuffer_t framebuffers[DRM_FRAMEBUFFER_MAX];
static uint32_t next_framebuffer_id = DRM_FIRST_FRAMEBUFFER_ID;
static struct drm_mode_modeinfo modes[DRM_MODE_MAX];
static uint32_t mode_count;
static uint32_t firmware_mode_index;
static uint32_t width_millimeters, height_millimeters;
static uint32_t vblank_sequence;

static struct {
    int enabled;
    uint32_t framebuffer_id;
    uint32_t x, y;
    struct drm_mode_modeinfo mode;
} crtc;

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

static drm_framebuffer_t *framebuffer_find(uint32_t id) {
    for (int slot = 0; slot < DRM_FRAMEBUFFER_MAX; slot++)
        if (id && framebuffers[slot].id == id) return &framebuffers[slot];
    return NULL;
}

static int64_t framebuffer_flush(const drm_framebuffer_t *framebuffer, const virtio_gpu_rectangle_t *rectangle) {
    uint64_t offset = (uint64_t)rectangle->y * framebuffer->pitch + (uint64_t)rectangle->x * DRM_BYTES_PER_PIXEL;
    if (!framebuffer->host_owns_contents && !virtio_gpu_transfer_to_host_2d(framebuffer->resource_id, rectangle, offset))
        return -EIO;
    return virtio_gpu_resource_flush(framebuffer->resource_id, rectangle) ? 0 : -EIO;
}

static int64_t scanout_set(const drm_framebuffer_t *framebuffer, uint32_t x, uint32_t y, const struct drm_mode_modeinfo *mode) {
    virtio_gpu_rectangle_t visible = { x, y, mode->hdisplay, mode->vdisplay };
    if (!virtio_gpu_set_scanout(DRM_SCANOUT_ID, framebuffer->resource_id, &visible)) return -EIO;
    crtc.enabled = 1;
    crtc.framebuffer_id = framebuffer->id;
    crtc.x = x;
    crtc.y = y;
    if (&crtc.mode != mode) drm_copy(&crtc.mode, mode, sizeof(*mode));
    return framebuffer_flush(framebuffer, &visible);
}

static int64_t scanout_disable(void) {
    virtio_gpu_rectangle_t none = { 0, 0, 0, 0 };
    crtc.enabled = 0;
    return virtio_gpu_set_scanout(DRM_SCANOUT_ID, 0, &none) ? 0 : -EIO;
}

static int viewport_fits(const drm_framebuffer_t *framebuffer, uint32_t x, uint32_t y, const struct drm_mode_modeinfo *mode) {
    return (uint64_t)x + mode->hdisplay <= framebuffer->width && (uint64_t)y + mode->vdisplay <= framebuffer->height;
}

static void framebuffer_remove(drm_framebuffer_t *framebuffer) {
    if (crtc.enabled && crtc.framebuffer_id == framebuffer->id) scanout_disable();
    gem_object_release(framebuffer->object);
    framebuffer->id = 0;
}

/* Like Linux fbdev restore on last close: the boot framebuffer comes back. */
void drm_mode_client_release(drm_client_t *client) {
    for (int slot = 0; slot < DRM_FRAMEBUFFER_MAX; slot++)
        if (framebuffers[slot].id && framebuffers[slot].owner == client) framebuffer_remove(&framebuffers[slot]);
    if (!crtc.enabled)
        scanout_set(&framebuffers[DRM_FIRMWARE_FRAMEBUFFER], 0, 0, &modes[firmware_mode_index]);
}

void drm_mode_initialize(void) {
    virtio_gpu_display_t display;
    virtio_gpu_display(&display);
    width_millimeters = display.width_millimeters;
    height_millimeters = display.height_millimeters;
    uint32_t firmware_width = (uint32_t)fb_get_width();
    uint32_t firmware_height = (uint32_t)fb_get_height();
    mode_build(&modes[mode_count++], display.width, display.height, 1);
    if (display.width != firmware_width || display.height != firmware_height) {
        firmware_mode_index = mode_count;
        mode_build(&modes[mode_count++], firmware_width, firmware_height, 0);
    }
    drm_framebuffer_t *firmware = &framebuffers[DRM_FIRMWARE_FRAMEBUFFER];
    firmware->id = next_framebuffer_id++;
    firmware->resource_id = VIRTIO_GPU_FIRMWARE_RESOURCE_ID;
    firmware->width = firmware_width;
    firmware->height = firmware_height;
    firmware->pitch = (uint32_t)fb_get_pitch();
    firmware->pixel_format = DRM_FORMAT_XRGB8888;
    crtc.enabled = 1;
    crtc.framebuffer_id = firmware->id;
    drm_copy(&crtc.mode, &modes[firmware_mode_index], sizeof(crtc.mode));
}

/* ── Resource queries ───────────────────────────────────────────────────── */

/* Stores id at array[index] if the caller's array has room, as Linux put_user loops do. */
static int id_store(uint64_t array, uint32_t capacity, uint32_t index, uint32_t id) {
    if (index >= capacity) return 0;
    return put_user(id, array + (uint64_t)index * sizeof(uint32_t));
}

int64_t drm_mode_getresources(drm_client_t *client, void *data) {
    struct drm_mode_card_res *resources = data;
    uint32_t count = 0;
    for (int slot = 0; slot < DRM_FRAMEBUFFER_MAX; slot++) {
        if (!framebuffers[slot].id || framebuffers[slot].owner != client) continue;
        if (id_store(resources->fb_id_ptr, resources->count_fbs, count++, framebuffers[slot].id)) return -EFAULT;
    }
    resources->count_fbs = count;
    if (id_store(resources->crtc_id_ptr, resources->count_crtcs, 0, DRM_CRTC_ID) ||
        id_store(resources->connector_id_ptr, resources->count_connectors, 0, DRM_CONNECTOR_ID) ||
        id_store(resources->encoder_id_ptr, resources->count_encoders, 0, DRM_ENCODER_ID)) return -EFAULT;
    resources->count_crtcs = 1;
    resources->count_connectors = 1;
    resources->count_encoders = 1;
    resources->min_width = DRM_DIMENSION_MIN;
    resources->max_width = DRM_DIMENSION_MAX;
    resources->min_height = DRM_DIMENSION_MIN;
    resources->max_height = DRM_DIMENSION_MAX;
    return 0;
}

int64_t drm_mode_getconnector(drm_client_t *client, void *data) {
    (void)client;
    struct drm_mode_get_connector *connector = data;
    if (connector->connector_id != DRM_CONNECTOR_ID) return -ENOENT;
    if (connector->count_modes >= mode_count) {
        if (copy_to_user(connector->modes_ptr, modes, (uint64_t)mode_count * sizeof(struct drm_mode_modeinfo)) < 0)
            return -EFAULT;
    }
    if (id_store(connector->encoders_ptr, connector->count_encoders, 0, DRM_ENCODER_ID)) return -EFAULT;
    connector->count_modes = mode_count;
    connector->count_props = 0;
    connector->count_encoders = 1;
    connector->encoder_id = crtc.enabled ? DRM_ENCODER_ID : 0;
    connector->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    connector->connector_type_id = DRM_CONNECTOR_TYPE_ID;
    connector->connection = DRM_MODE_CONNECTED;
    connector->mm_width = width_millimeters;
    connector->mm_height = height_millimeters;
    connector->subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
    return 0;
}

int64_t drm_mode_getencoder(drm_client_t *client, void *data) {
    (void)client;
    struct drm_mode_get_encoder *encoder = data;
    if (encoder->encoder_id != DRM_ENCODER_ID) return -ENOENT;
    encoder->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
    encoder->crtc_id = crtc.enabled ? DRM_CRTC_ID : 0;
    encoder->possible_crtcs = DRM_CRTC_MASK;
    encoder->possible_clones = DRM_ENCODER_MASK;
    return 0;
}

int64_t drm_mode_getcrtc(drm_client_t *client, void *data) {
    (void)client;
    struct drm_mode_crtc *request = data;
    if (request->crtc_id != DRM_CRTC_ID) return -ENOENT;
    request->fb_id = crtc.enabled ? crtc.framebuffer_id : 0;
    request->x = crtc.x;
    request->y = crtc.y;
    request->gamma_size = 0;
    request->mode_valid = (uint32_t)crtc.enabled;
    if (crtc.enabled) drm_copy(&request->mode, &crtc.mode, sizeof(request->mode));
    else drm_zero(&request->mode, sizeof(request->mode));
    return 0;
}

/* ── Mode setting ───────────────────────────────────────────────────────── */

static int64_t connectors_check(const struct drm_mode_crtc *request) {
    if (request->count_connectors == 0 || request->count_connectors > DRM_CONNECTOR_COUNT) return -EINVAL;   /* as Linux */
    for (uint32_t index = 0; index < request->count_connectors; index++) {
        uint32_t connector_id;
        if (get_user(connector_id, request->set_connectors_ptr + (uint64_t)index * sizeof(uint32_t)) < 0) return -EFAULT;
        if (connector_id != DRM_CONNECTOR_ID) return -ENOENT;
    }
    return 0;
}

int64_t drm_mode_setcrtc(drm_client_t *client, void *data) {
    (void)client;
    struct drm_mode_crtc *request = data;
    if (request->crtc_id != DRM_CRTC_ID) return -ENOENT;
    if (!request->mode_valid) {
        if (request->fb_id || request->count_connectors) return -EINVAL;
        return scanout_disable();
    }
    uint32_t framebuffer_id = request->fb_id == DRM_KEEP_CURRENT_FRAMEBUFFER ? crtc.framebuffer_id : request->fb_id;
    if (request->fb_id == DRM_KEEP_CURRENT_FRAMEBUFFER && !crtc.enabled) return -EINVAL;
    drm_framebuffer_t *framebuffer = framebuffer_find(framebuffer_id);
    if (!framebuffer) return -ENOENT;
    const struct drm_mode_modeinfo *mode = &request->mode;
    if (!mode->hdisplay || !mode->vdisplay || mode->hdisplay > DRM_DIMENSION_MAX || mode->vdisplay > DRM_DIMENSION_MAX)
        return -EINVAL;
    if (!viewport_fits(framebuffer, request->x, request->y, mode)) return -ENOSPC;
    int64_t result = connectors_check(request);
    if (result) return result;
    return scanout_set(framebuffer, request->x, request->y, mode);
}

int64_t drm_mode_page_flip(drm_client_t *client, void *data) {
    struct drm_mode_crtc_page_flip *flip = data;
    if (flip->crtc_id != DRM_CRTC_ID) return -ENOENT;
    if ((flip->flags & ~(uint32_t)DRM_MODE_PAGE_FLIP_FLAGS) || (flip->flags & DRM_MODE_PAGE_FLIP_ASYNC) || flip->reserved)
        return -EINVAL;
    if (!crtc.enabled) return -EINVAL;
    drm_framebuffer_t *framebuffer = framebuffer_find(flip->fb_id);
    if (!framebuffer) return -ENOENT;
    if (framebuffer->pixel_format != framebuffer_find(crtc.framebuffer_id)->pixel_format) return -EINVAL;
    if (!viewport_fits(framebuffer, crtc.x, crtc.y, &crtc.mode)) return -ENOSPC;
    int64_t result = scanout_set(framebuffer, crtc.x, crtc.y, &crtc.mode);
    if (result || !(flip->flags & DRM_MODE_PAGE_FLIP_EVENT)) return result;
    uint64_t now = drm_monotonic_microseconds();
    struct drm_event_vblank event = {
        .base = { DRM_EVENT_FLIP_COMPLETE, sizeof(struct drm_event_vblank) },
        .user_data = flip->user_data,
        .tv_sec = (uint32_t)(now / MICROSECONDS_PER_SECOND),
        .tv_usec = (uint32_t)(now % MICROSECONDS_PER_SECOND),
        .sequence = ++vblank_sequence,
        .crtc_id = DRM_CRTC_ID,
    };
    drm_event_queue(client, &event);
    return 0;
}

static int64_t clips_flush(const struct drm_mode_fb_dirty_cmd *dirty, drm_framebuffer_t *framebuffer,
                           const struct drm_clip_rect *clips, int copy_pairs) {
    if (!crtc.enabled || crtc.framebuffer_id != framebuffer->id) return 0;
    if (!dirty->num_clips) {
        virtio_gpu_rectangle_t whole = { 0, 0, framebuffer->width, framebuffer->height };
        return framebuffer_flush(framebuffer, &whole);
    }
    for (uint32_t index = (uint32_t)copy_pairs; index < dirty->num_clips; index += 1u + (uint32_t)copy_pairs) {
        uint32_t right = clips[index].x2 < framebuffer->width ? clips[index].x2 : framebuffer->width;
        uint32_t bottom = clips[index].y2 < framebuffer->height ? clips[index].y2 : framebuffer->height;
        if (clips[index].x1 >= right || clips[index].y1 >= bottom) continue;
        virtio_gpu_rectangle_t damage = { clips[index].x1, clips[index].y1, right - clips[index].x1, bottom - clips[index].y1 };
        int64_t result = framebuffer_flush(framebuffer, &damage);
        if (result) return result;
    }
    return 0;
}

int64_t drm_mode_dirtyfb(drm_client_t *client, void *data) {
    (void)client;
    struct drm_mode_fb_dirty_cmd *dirty = data;
    drm_framebuffer_t *framebuffer = framebuffer_find(dirty->fb_id);
    if (!framebuffer) return -ENOENT;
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
    int64_t result = clips_flush(dirty, framebuffer, clips, copy_pairs);
    kfree(clips);
    return result;
}

/* ── Framebuffer objects ────────────────────────────────────────────────── */

static int64_t framebuffer_add(drm_client_t *client, struct drm_mode_fb_cmd2 *command) {
    if (command->flags) return -EINVAL;
    if (command->pixel_format != DRM_FORMAT_XRGB8888 && command->pixel_format != DRM_FORMAT_ARGB8888) return -EINVAL;
    if (command->width < DRM_DIMENSION_MIN || command->width > DRM_DIMENSION_MAX ||
        command->height < DRM_DIMENSION_MIN || command->height > DRM_DIMENSION_MAX) return -EINVAL;
    gem_object_t *object = drm_handle_lookup(client, command->handles[0]);
    if (!object) return -ENOENT;
    if (command->offsets[0] || command->pitches[0] < command->width * DRM_BYTES_PER_PIXEL ||
        (object->pitch && command->pitches[0] != object->pitch) ||
        (uint64_t)command->pitches[0] * command->height > object->size) return -EINVAL;
    drm_framebuffer_t *framebuffer = NULL;
    for (int slot = 0; slot < DRM_FRAMEBUFFER_MAX && !framebuffer; slot++)
        if (!framebuffers[slot].id) framebuffer = &framebuffers[slot];
    if (!framebuffer) return -ENOMEM;
    gem_object_reference(object);
    framebuffer->id = next_framebuffer_id++;
    framebuffer->owner = client;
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

int64_t drm_mode_addfb2(drm_client_t *client, void *data) {
    return framebuffer_add(client, (struct drm_mode_fb_cmd2 *)data);
}

int64_t drm_mode_addfb(drm_client_t *client, void *data) {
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
    int64_t result = framebuffer_add(client, &command);
    legacy->fb_id = command.fb_id;
    return result;
}

int64_t drm_mode_rmfb(drm_client_t *client, void *data) {
    drm_framebuffer_t *framebuffer = framebuffer_find(*(uint32_t *)data);
    if (!framebuffer || framebuffer->owner != client) return -ENOENT;
    framebuffer_remove(framebuffer);
    return 0;
}

/* ── Dumb buffers ───────────────────────────────────────────────────────── */

int64_t drm_mode_create_dumb(drm_client_t *client, void *data) {
    struct drm_mode_create_dumb *dumb = data;
    if (!dumb->width || !dumb->height || !dumb->bpp || dumb->flags) return -EINVAL;
    if (dumb->bpp != BITS_PER_PIXEL || dumb->width > DRM_DIMENSION_MAX || dumb->height > DRM_DIMENSION_MAX)
        return -EINVAL;
    uint32_t pitch = dumb->width * DRM_BYTES_PER_PIXEL;
    gem_object_t *object = gem_object_allocate((uint64_t)pitch * dumb->height, 1);
    if (!object) return -ENOMEM;
    object->pitch = pitch;
    int created = virtio_gpu_resource_create_2d(object->resource_id, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, dumb->width, dumb->height);
    int64_t result = gem_object_publish(client, object, created, &dumb->handle);
    if (result) return result;
    dumb->pitch = pitch;
    dumb->size = object->size;
    return 0;
}

int64_t drm_mode_map_dumb(drm_client_t *client, void *data) {
    struct drm_mode_map_dumb *map = data;
    gem_object_t *object = drm_handle_lookup(client, map->handle);
    if (!object) return -ENOENT;
    map->offset = object->map_offset;
    return 0;
}

int64_t drm_mode_destroy_dumb(drm_client_t *client, void *data) {
    return drm_handle_close(client, ((struct drm_mode_destroy_dumb *)data)->handle);
}
