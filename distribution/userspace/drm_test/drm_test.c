/* distribution/userspace/drm_test/drm_test.c — DRM smoke test: KMS dumb-buffer scanout on card0, virgl context on renderD128 (see docs/drivers/graphics.md). */
#include <stddef.h>
#include "syscall.h"
#include "drm_uapi.h"

#define SYS_ioctl                 16
#define O_RDWR                    2
#define NAME_BUFFER_SIZE          32
#define MODE_LIST_SIZE            64      /* Linux DRM copies the mode list only when all of it fits */
#define FLIP_USER_DATA            0x0CA21AULL
#define POLL_TIMEOUT_MILLISECONDS 1000
#define VIRTIO_GPU_CAPSET_VIRGL   1
#define VIRTIO_GPU_CAPSET_VIRGL2  2
#define CAPSET_PROBE_SIZE         64
#define PIPE_TEXTURE_2D           2
#define VIRGL_FORMAT_B8G8R8X8     2
#define VIRGL_BIND_RENDER_TARGET  (1 << 1)
#define VIRGL_CCMD_NOP            0
#define TEXTURE_SIZE              64
#define BYTES_PER_PIXEL           4
#define PATTERN_MASK              0xFF
#define COLOR_DEPTH               24
#define DRM_PAGE_SIZE             4096
#define ISOLATION_PATTERN         0x15014700u
#define PRIME_PATTERN             0x0FF10AD0u
#define MANY_OBJECTS              10000
#define SMALL_DUMB_SIDE           32
#define LARGE_DUMB_SIDE           4096    /* 64 MiB: 32 runs of 2 MiB, mapped page by page */
#define ENOENT                    2
#define EACCES                    13
#define EBUSY                     16
#define EINVAL                    22
#define ERANGE                    34
#define EOPNOTSUPP                95
#define CURSOR_SIDE               64
#define OVERLAY_PLANE_TYPE        0       /* Linux DRM_PLANE_TYPE_OVERLAY, PRIMARY and CURSOR */
#define PRIMARY_PLANE_TYPE        1
#define CURSOR_PLANE_TYPE         2
#define OVERLAY_SIDE              64
#define PLANE_LIST_SIZE           48      /* three planes for each of up to 16 outputs */
#define MICROSECONDS_PER_SECOND   1000000
#define COMMAND_LINE_SIZE         512
#define FRAME_MICROSECONDS_MINIMUM 16000  /* every advertised mode refreshes at 60 Hz: 16.67 ms */
#define FRAME_MICROSECONDS_MAXIMUM 17400
#define TIMED_FRAMES              3
#define ARGB_DEPTH                32      /* legacy ADDFB depth 32 means ARGB8888 */
#define SYS_clone                 56
#define SYS_futex                 202
#define FUTEX_WAIT                0
#define FUTEX_WAKE                1
#define CLONE_THREAD_FLAGS        0x50F00 /* CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM */
#define RACE_THREADS              4
#define RACE_ROUNDS               64
#define RACE_STACK_BYTES          16384
#define RACE_PATTERN_STRIDE       0x01000000u

typedef struct {
    uint32_t handle;
    uint32_t framebuffer_id;
    uint32_t pitch;
    uint64_t size;
    uint32_t *pixels;
} dumb_buffer_t;

/* A card's first output: its CRTC, connector and encoder, the preferred mode, and the CRTC state to restore. */
typedef struct {
    uint32_t crtc_id, connector_id, encoder_id, crtc_count;
    struct drm_mode_modeinfo modes[MODE_LIST_SIZE];
    struct drm_mode_crtc saved;
} output_t;

static int64_t drm_ioctl(int file_descriptor, uint32_t request, void *argument) {
    return sc3(SYS_ioctl, file_descriptor, request, argument);
}

/* As libdrm's drmModeGetConnector: a first call without a mode list makes the driver probe the output (Linux DRM). */
static int connector_get(int card, struct drm_mode_get_connector *query) {
    struct drm_mode_get_connector probe = { .connector_id = query->connector_id };
    uint32_t capacity = query->count_modes;
    return drm_ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &probe) || drm_ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, query) ||
           query->count_modes > capacity;
}

static void log_number(const char *prefix, uint32_t value, const char *suffix) {
    char line[96];
    char *end = line;
    for (const char *text = prefix; *text; text++) *end++ = *text;
    end = u32_to_dec(end, value);
    for (const char *text = suffix; *text; text++) *end++ = *text;
    *end = '\0';
    serial_log(line);
}

static int fail(const char *step) {
    serial_log("[drm-test] FAILED: ");
    serial_log(step);
    serial_log("\n");
    return 0;
}

/* The KMS driver under test: the firmware framebuffer, kernel/drm's virtio-gpu, or Linux's virtio_gpu, bochs or cirrus-qemu (ocarina.drm=linux). */
typedef enum {
    DRIVER_UNKNOWN, DRIVER_FIRMWARE, DRIVER_NATIVE_VIRTIO, DRIVER_LINUX_VIRTIO, DRIVER_LINUX_BOCHS, DRIVER_LINUX_CIRRUS
} kms_driver_t;

static kms_driver_t version_check(int card, int linux_graphics) {
    char name[NAME_BUFFER_SIZE];
    struct drm_version version;
    mem_set(&version, 0, sizeof(version));
    if (drm_ioctl(card, DRM_IOCTL_VERSION, &version)) return fail("DRM_IOCTL_VERSION");
    if (version.name_len >= NAME_BUFFER_SIZE) return fail("driver name length");
    version.name = (uint64_t)name;
    if (drm_ioctl(card, DRM_IOCTL_VERSION, &version)) return fail("DRM_IOCTL_VERSION (name)");
    name[version.name_len] = '\0';
    char prefix[NAME_BUFFER_SIZE + 32];   // one write: lines of programs starting at the same time cannot split it
    char *end = prefix;
    for (const char *text = "[drm-test] driver "; *text; text++) *end++ = *text;
    for (const char *text = name; *text; text++) *end++ = *text;
    for (const char *text = " version "; *text; text++) *end++ = *text;
    *end = '\0';
    log_number(prefix, (uint32_t)version.version_major, ".");
    log_number("", (uint32_t)version.version_minor, "\n");
    if (str_eq(name, "simpledrm")) return DRIVER_FIRMWARE;
    if (str_eq(name, "bochs-drm") && linux_graphics) return DRIVER_LINUX_BOCHS;
    if (str_eq(name, "cirrus-qemu") && linux_graphics) return DRIVER_LINUX_CIRRUS;
    if (str_eq(name, "virtio_gpu")) return linux_graphics ? DRIVER_LINUX_VIRTIO : DRIVER_NATIVE_VIRTIO;
    fail("driver name");
    return DRIVER_UNKNOWN;
}

static int dumb_buffer_create(int card, const struct drm_mode_modeinfo *mode, uint32_t color, dumb_buffer_t *buffer) {
    struct drm_mode_create_dumb create;
    mem_set(&create, 0, sizeof(create));
    create.width = mode->hdisplay;
    create.height = mode->vdisplay;
    create.bpp = BYTES_PER_PIXEL * 8;
    if (drm_ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create)) return fail("MODE_CREATE_DUMB");
    struct drm_mode_map_dumb map = { create.handle, 0, 0 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map)) return fail("MODE_MAP_DUMB");
    buffer->handle = create.handle;
    buffer->pitch = create.pitch;
    buffer->size = create.size;
    buffer->pixels = (uint32_t *)sys_mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (int64_t)map.offset);
    if ((int64_t)buffer->pixels < 0) return fail("mmap of dumb buffer");
    for (uint32_t row = 0; row < create.height; row++)
        for (uint32_t column = 0; column < create.width; column++)
            buffer->pixels[row * (create.pitch / BYTES_PER_PIXEL) + column] = color ^ ((row ^ column) & PATTERN_MASK);
    struct drm_mode_fb_cmd framebuffer = { 0, create.width, create.height, create.pitch, BYTES_PER_PIXEL * 8, COLOR_DEPTH, create.handle };
    if (drm_ioctl(card, DRM_IOCTL_MODE_ADDFB, &framebuffer)) return fail("MODE_ADDFB");
    buffer->framebuffer_id = framebuffer.fb_id;
    return 1;
}

static void dumb_buffer_destroy(int card, dumb_buffer_t *buffer) {
    drm_ioctl(card, DRM_IOCTL_MODE_RMFB, &buffer->framebuffer_id);
    sys_munmap(buffer->pixels, buffer->size);
    struct drm_mode_destroy_dumb destroy = { buffer->handle };
    drm_ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
}

static int crtc_set(int card, uint32_t crtc_id, uint32_t framebuffer_id, uint32_t *connector_id,
                    const struct drm_mode_modeinfo *mode) {
    struct drm_mode_crtc crtc;
    mem_set(&crtc, 0, sizeof(crtc));
    crtc.crtc_id = crtc_id;
    crtc.fb_id = framebuffer_id;
    crtc.set_connectors_ptr = (uint64_t)connector_id;
    crtc.count_connectors = framebuffer_id != 0;   // no framebuffer: the CRTC goes off, without connectors or mode
    crtc.mode_valid = framebuffer_id != 0;
    const uint8_t *source = (const uint8_t *)mode;
    uint8_t *destination = (uint8_t *)&crtc.mode;
    for (uint64_t index = 0; index < sizeof(*mode); index++) destination[index] = source[index];
    return drm_ioctl(card, DRM_IOCTL_MODE_SETCRTC, &crtc) == 0;
}

static int page_flip_check(int card, uint32_t crtc_id, uint32_t framebuffer_id) {
    struct drm_mode_crtc_page_flip flip = { crtc_id, framebuffer_id, DRM_MODE_PAGE_FLIP_EVENT, 0, FLIP_USER_DATA };
    if (drm_ioctl(card, DRM_IOCTL_MODE_PAGE_FLIP, &flip)) return fail("MODE_PAGE_FLIP");
    pollfd_t poll_entry = { card, POLLIN, 0 };
    if (sys_poll(&poll_entry, 1, POLL_TIMEOUT_MILLISECONDS) != 1) return fail("poll for flip event");
    struct drm_event_vblank event;
    if (sys_read(card, &event, sizeof(event)) != sizeof(event) || event.base.type != DRM_EVENT_FLIP_COMPLETE ||
        event.user_data != FLIP_USER_DATA) return fail("flip event");
    serial_log("[drm-test] page flip event received\n");
    return 1;
}

typedef struct {
    uint32_t id;
    uint64_t value;
} property_t;

static property_t property_find(int card, uint32_t object, const char *name) {
    uint32_t ids[16];
    uint64_t values[16];
    property_t found = { 0, 0 };
    struct drm_mode_obj_get_properties query = { (uint64_t)ids, (uint64_t)values, 16, object, 0 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &query) || query.count_props > 16) return found;
    for (unsigned index = 0; index < query.count_props; index++) {
        struct drm_mode_get_property property = { .prop_id = ids[index] };
        if (drm_ioctl(card, DRM_IOCTL_MODE_GETPROPERTY, &property)) return found;
        if (!str_eq(property.name, name)) continue;
        found.id = ids[index];
        found.value = values[index];
    }
    return found;
}

typedef struct {
    int card;
    uint32_t crtc_id, connector_id;
    const struct drm_mode_modeinfo *mode;
    const dumb_buffer_t *front, *back;
} kms_setup_t;

/* GETFB and GETFB2 give the master a fresh handle to the buffer behind a framebuffer. */
static int getfb_check(int card, const dumb_buffer_t *front, const struct drm_mode_modeinfo *mode) {
    struct drm_mode_fb_cmd2 fb = { .fb_id = front->framebuffer_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETFB2, &fb) || !fb.handles[0] || fb.handles[0] == front->handle ||
        fb.width != mode->hdisplay || fb.height != mode->vdisplay) return fail("GETFB2 handle");
    struct drm_gem_close close = { fb.handles[0], 0 };
    if (drm_ioctl(card, DRM_IOCTL_GEM_CLOSE, &close)) return fail("GETFB2 close");
    struct drm_mode_fb_cmd legacy = { .fb_id = front->framebuffer_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETFB, &legacy) || !legacy.handle || legacy.handle == front->handle ||
        legacy.pitch != fb.pitches[0] || legacy.depth != COLOR_DEPTH) return fail("GETFB");
    close.handle = legacy.handle;
    if (drm_ioctl(card, DRM_IOCTL_GEM_CLOSE, &close)) return fail("GETFB close");
    return 1;
}

static int legacy_overlay_check(const kms_setup_t *setup, uint32_t overlay_id) {
    int card = setup->card;
    const struct drm_mode_modeinfo *mode = setup->mode;
    const dumb_buffer_t *front = setup->front;
    uint32_t crtc_id = setup->crtc_id, formats[2];
    struct drm_mode_get_plane plane = { .count_format_types = 2, .format_type_ptr = (uint64_t)formats };
    struct drm_mode_set_plane overlay = {
        .plane_id = overlay_id, .crtc_id = crtc_id, .fb_id = setup->back->framebuffer_id,
        .crtc_w = 32, .crtc_h = 32, .crtc_x = 20, .crtc_y = 20, .src_w = 32U << 16, .src_h = 32U << 16
    };
    uint32_t original = front->pixels[20 * mode->hdisplay + 20];
    if (drm_ioctl(card, DRM_IOCTL_MODE_SETPLANE, &overlay)) return fail("overlay enable");
    plane.plane_id = overlay_id;
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id != setup->back->framebuffer_id ||
        plane.count_format_types != 1) return fail("overlay query");
    overlay.crtc_x = mode->hdisplay;
    if (drm_ioctl(card, DRM_IOCTL_MODE_SETPLANE, &overlay) != -EINVAL) return fail("overlay overflow");
    overlay.fb_id = 0;
    if (drm_ioctl(card, DRM_IOCTL_MODE_SETPLANE, &overlay) || front->pixels[20 * mode->hdisplay + 20] != original) return fail("overlay disable");
    serial_log("[drm-test] overlay passed\n");
    return 1;
}

/* Detaches the complete pipeline, then restores it with one atomic modeset. */
static int pipeline_cycle_check(const kms_setup_t *setup, struct drm_mode_atomic *request, uint32_t plane_id, uint32_t blob_id) {
    int card = setup->card;
    uint32_t crtc_id = setup->crtc_id;
    const struct drm_mode_modeinfo *mode = setup->mode;
    const dumb_buffer_t *back = setup->back;
    uint32_t formats[2];
    struct drm_mode_get_plane plane = { .plane_id = plane_id, .count_format_types = 2, .format_type_ptr = (uint64_t)formats };
    struct drm_mode_modeinfo copy;
    struct drm_mode_get_blob readback = { blob_id, sizeof(copy), (uint64_t)&copy };
    uint32_t path_props[] = {
        property_find(card, plane_id, "FB_ID").id, property_find(card, plane_id, "CRTC_ID").id,
        property_find(card, plane_id, "SRC_W").id,
        property_find(card, plane_id, "SRC_H").id,
        property_find(card, plane_id, "CRTC_W").id,
        property_find(card, plane_id, "CRTC_H").id,
        property_find(card, crtc_id, "MODE_ID").id, property_find(card, crtc_id, "ACTIVE").id,
        property_find(card, setup->connector_id, "CRTC_ID").id
    };
    uint64_t off[9] = {0};
    uint64_t on[] = { back->framebuffer_id, crtc_id, (uint64_t)mode->hdisplay << 16,
        (uint64_t)mode->vdisplay << 16, mode->hdisplay, mode->vdisplay, blob_id, 1, crtc_id };
    ((uint32_t *)request->count_props_ptr)[0] = 6;
    request->props_ptr = (uint64_t)path_props;
    request->prop_values_ptr = (uint64_t)off;
    request->flags = 0;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, request) != -EINVAL) return fail("missing modeset flag");
    request->flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, request) ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id || plane.crtc_id) return fail("atomic disable");
    request->prop_values_ptr = (uint64_t)on;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, request)) return fail("atomic enable");
    struct drm_mode_destroy_blob destroy = { blob_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_DESTROYPROPBLOB, &destroy) ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETPROPBLOB, &readback) != -ENOENT ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id != back->framebuffer_id) return fail("atomic lifetime");
    return 1;
}

/* SETPLANE on the primary plane puts the front buffer back. */
static int primary_setplane_check(const kms_setup_t *setup, uint32_t plane_id) {
    const struct drm_mode_modeinfo *mode = setup->mode;
    struct drm_mode_set_plane restore = {
        .plane_id = plane_id, .crtc_id = setup->crtc_id, .fb_id = setup->front->framebuffer_id,
        .crtc_w = mode->hdisplay, .crtc_h = mode->vdisplay,
        .src_w = (uint32_t)mode->hdisplay << 16, .src_h = (uint32_t)mode->vdisplay << 16
    };
    return drm_ioctl(setup->card, DRM_IOCTL_MODE_SETPLANE, &restore) ? fail("SETPLANE") : 1;
}

static int atomic_check(const kms_setup_t *setup) {
    int card = setup->card;
    uint32_t crtc_id = setup->crtc_id, connector = setup->connector_id;
    const struct drm_mode_modeinfo *mode = setup->mode;
    const dumb_buffer_t *front = setup->front, *back = setup->back;
    uint32_t plane_id = 0, overlay_id = 0, formats[2];
    struct drm_mode_get_plane_res planes = { (uint64_t)&overlay_id, 1 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) || !planes.count_planes || !overlay_id) return fail("legacy planes");
    unsigned outputs = planes.count_planes;
    planes.plane_id_ptr = (uint64_t)&plane_id;
    struct drm_set_client_cap cap = { DRM_CLIENT_CAP_ATOMIC, 1 };
    if (drm_ioctl(card, DRM_IOCTL_SET_CLIENT_CAP, &cap)) return fail("atomic cap");
    planes.count_planes = 1;
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) || planes.count_planes != 2 * outputs) return fail("primary plane");
    struct drm_mode_get_plane plane = { .plane_id = plane_id, .count_format_types = 2, .format_type_ptr = (uint64_t)formats };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id != front->framebuffer_id ||
        plane.count_format_types != 2 || formats[0] != DRM_FORMAT_XRGB8888) return fail("GETPLANE");
    if (!getfb_check(card, front, mode)) return 0;
    struct drm_mode_create_blob blob = { (uint64_t)mode, sizeof(*mode), 0 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob)) return fail("CREATEPROPBLOB");
    struct drm_mode_modeinfo copy;
    struct drm_mode_get_blob readback = { blob.blob_id, sizeof(copy), (uint64_t)&copy };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPROPBLOB, &readback) || copy.clock != mode->clock) return fail("GETPROPBLOB");
    uint32_t ids[] = { plane_id, crtc_id, connector }, counts[] = { 2, 2, 1 };
    uint32_t props[] = {
        property_find(card, plane_id, "FB_ID").id,
        property_find(card, plane_id, "SRC_X").id,
        property_find(card, crtc_id, "MODE_ID").id,
        property_find(card, crtc_id, "ACTIVE").id,
        property_find(card, connector, "CRTC_ID").id
    };
    uint64_t values[] = { back->framebuffer_id, 0, blob.blob_id, 1, crtc_id };
    struct drm_mode_atomic request = {
        DRM_MODE_ATOMIC_TEST_ONLY, 3, (uint64_t)ids, (uint64_t)counts, (uint64_t)props, (uint64_t)values, 0, FLIP_USER_DATA
    };
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request)) return fail("atomic test only");
    request.flags = 0;
    values[1] = 1;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request) != -EINVAL) return fail("atomic fractional offset");
    values[1] = 0;
    counts[2] = UINT32_MAX;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request) != -EINVAL) return fail("atomic count overflow");
    counts[2] = 1;
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id != front->framebuffer_id) return fail("atomic rollback");
    request.flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_NONBLOCK;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request)) return fail("atomic commit");
    pollfd_t poll_entry = { card, POLLIN, 0 };
    struct drm_event_vblank event;
    if (sys_poll(&poll_entry, 1, POLL_TIMEOUT_MILLISECONDS) != 1 || sys_read(card, &event, sizeof(event)) != sizeof(event) ||
        event.user_data != FLIP_USER_DATA || event.crtc_id != crtc_id || event.base.type != DRM_EVENT_FLIP_COMPLETE)
        return fail("atomic event");
    if (!pipeline_cycle_check(setup, &request, plane_id, blob.blob_id)) return 0;
    if (!primary_setplane_check(setup, plane_id) || !legacy_overlay_check(setup, overlay_id)) return 0;
    serial_log("[drm-test] atomic KMS passed\n");
    return 1;
}

static int64_t reply_microseconds(const union drm_wait_vblank *wait) {
    return wait->reply.tval_sec * MICROSECONDS_PER_SECOND + wait->reply.tval_usec;
}


static int64_t cursor_commit(int card, uint32_t cursor, const uint32_t *props, const uint64_t *values) {
    uint32_t count = 0;
    while (props[count]) count++;
    struct drm_mode_atomic request = {
        DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, 1, (uint64_t)&cursor, (uint64_t)&count,
        (uint64_t)props, (uint64_t)values, 0, FLIP_USER_DATA
    };
    int64_t result = drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request);
    if (result) return result;
    pollfd_t poll_entry = { card, POLLIN, 0 };
    struct drm_event_vblank event;
    if (sys_poll(&poll_entry, 1, POLL_TIMEOUT_MILLISECONDS) != 1 || sys_read(card, &event, sizeof(event)) != sizeof(event) ||
        event.base.type != DRM_EVENT_FLIP_COMPLETE || event.user_data != FLIP_USER_DATA) return -EBUSY;
    return 0;
}

/* The first plane of a type that can show on the first CRTC. */
static uint32_t plane_of_type(int card, uint64_t type) {
    uint32_t planes[PLANE_LIST_SIZE];
    struct drm_mode_get_plane_res resources = { (uint64_t)planes, PLANE_LIST_SIZE };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANERESOURCES, &resources) || resources.count_planes > PLANE_LIST_SIZE) return 0;
    for (unsigned index = 0; index < resources.count_planes; index++) {
        struct drm_mode_get_plane plane = { .plane_id = planes[index] };
        if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || !(plane.possible_crtcs & 1)) continue;
        if (property_find(card, planes[index], "type").value == type) return planes[index];
    }
    return 0;
}

/* Linux 6.8: an atomic client sees the virtualized cursor plane only after it promises to set the hotspot. */
static uint32_t cursor_plane_find(int card) {
    struct drm_set_client_cap cap = { DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, 1 };
    if (plane_of_type(card, CURSOR_PLANE_TYPE) || drm_ioctl(card, DRM_IOCTL_SET_CLIENT_CAP, &cap)) return 0;
    return plane_of_type(card, CURSOR_PLANE_TYPE);
}

/* Shows, moves and replaces a 64x64 ARGB cursor through atomic commits; RMFB switches the plane off. */
static int cursor_plane_check(int card, uint32_t crtc_id) {
    uint32_t cursor = cursor_plane_find(card);
    if (!cursor) return fail("cursor plane");
    struct drm_mode_modeinfo size = { .hdisplay = CURSOR_SIDE, .vdisplay = CURSOR_SIDE };
    dumb_buffer_t image;
    if (!dumb_buffer_create(card, &size, 0xff3080c0U, &image)) return 0;
    struct drm_mode_fb_cmd argb = {
        0, CURSOR_SIDE, CURSOR_SIDE, CURSOR_SIDE * BYTES_PER_PIXEL, BYTES_PER_PIXEL * 8, ARGB_DEPTH, image.handle
    };
    if (drm_ioctl(card, DRM_IOCTL_MODE_ADDFB, &argb)) return fail("cursor framebuffer");
    const char *names[] = { "FB_ID", "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_W", "SRC_H", "HOTSPOT_X", "HOTSPOT_Y" };
    enum { NAME_COUNT = sizeof(names) / sizeof(names[0]) };
    uint32_t props[NAME_COUNT + 1] = { 0 };
    for (unsigned index = 0; index < NAME_COUNT; index++) props[index] = property_find(card, cursor, names[index]).id;
    uint64_t values[] = { argb.fb_id, crtc_id, (uint64_t)-8, 40, CURSOR_SIDE, CURSOR_SIDE,
                          (uint64_t)CURSOR_SIDE << 16, (uint64_t)CURSOR_SIDE << 16, 8, 8 };
    values[4] = CURSOR_SIDE / 2;
    int64_t scaled = cursor_commit(card, cursor, props, values);   // Linux's plane check answers -ERANGE, kernel/drm -EINVAL
    if (scaled != -EINVAL && scaled != -ERANGE) return fail("scaled cursor accepted");
    values[4] = CURSOR_SIDE;
    if (cursor_commit(card, cursor, props, values)) return fail("cursor plane show");
    struct drm_mode_get_plane plane = { .plane_id = cursor };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id != argb.fb_id || plane.crtc_id != crtc_id ||
        (int64_t)property_find(card, cursor, "CRTC_X").value != -8) return fail("cursor plane state");
    uint32_t move[] = { props[2], props[3], 0 };
    uint64_t position[] = { 100, 120 };
    if (cursor_commit(card, cursor, move, position) || property_find(card, cursor, "CRTC_Y").value != 120)
        return fail("cursor plane move");
    plane.count_format_types = 0;
    if (drm_ioctl(card, DRM_IOCTL_MODE_RMFB, &argb.fb_id) ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || plane.fb_id || plane.crtc_id) return fail("cursor plane RMFB");
    dumb_buffer_destroy(card, &image);
    serial_log("[drm-test] cursor plane passed\n");
    return 1;
}

/* Timestamps are frame starts: frames apart by n are n periods apart. */
static int vblank_timing_check(int card) {
    union drm_wait_vblank wait = { .request = { DRM_VBLANK_RELATIVE, 0, 0 } };
    if (drm_ioctl(card, DRM_IOCTL_WAIT_VBLANK, &wait)) return fail("vblank query");
    uint32_t start = wait.reply.sequence;
    int64_t started = reply_microseconds(&wait);
    wait.request.sequence = 1;
    if (drm_ioctl(card, DRM_IOCTL_WAIT_VBLANK, &wait) || (int32_t)(wait.reply.sequence - start) < 1)
        return fail("relative vblank");
    wait.request.sequence = TIMED_FRAMES;
    if (drm_ioctl(card, DRM_IOCTL_WAIT_VBLANK, &wait)) return fail("relative vblank");
    int64_t frames = (int32_t)(wait.reply.sequence - start), elapsed = reply_microseconds(&wait) - started;
    if (frames < TIMED_FRAMES || elapsed < frames * FRAME_MICROSECONDS_MINIMUM || elapsed > frames * FRAME_MICROSECONDS_MAXIMUM)
        return fail("vblank timestamps");
    return 1;
}

static int64_t plane_commit(int card, uint32_t plane, const uint32_t *props, const uint64_t *values) {
    uint32_t count = 0;
    while (props[count]) count++;
    struct drm_mode_atomic request = { 0, 1, (uint64_t)&plane, (uint64_t)&count, (uint64_t)props, (uint64_t)values, 0, 0 };
    return drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request);
}

static uint32_t plane_framebuffer(int card, uint32_t plane_id) {
    struct drm_mode_get_plane plane = { .plane_id = plane_id };
    return drm_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) ? 0 : plane.fb_id;
}

/* The overlay is an atomic plane, and after CLOSEFB its framebuffer lives exactly as long as the plane shows it. */
static int overlay_lifetime_check(int card, uint32_t crtc_id) {
    uint32_t overlay = plane_of_type(card, OVERLAY_PLANE_TYPE);
    if (!overlay) return fail("overlay plane");
    struct drm_mode_modeinfo size = { .hdisplay = OVERLAY_SIDE, .vdisplay = OVERLAY_SIDE };
    dumb_buffer_t image;
    if (!dumb_buffer_create(card, &size, 0x00406080U, &image)) return 0;
    const char *names[] = { "FB_ID", "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_W", "SRC_H" };
    enum { NAME_COUNT = sizeof(names) / sizeof(names[0]) };
    uint32_t props[NAME_COUNT + 1] = { 0 };
    for (unsigned index = 0; index < NAME_COUNT; index++) props[index] = property_find(card, overlay, names[index]).id;
    uint64_t values[] = { image.framebuffer_id, crtc_id, 16, 16, OVERLAY_SIDE, OVERLAY_SIDE,
                          (uint64_t)OVERLAY_SIDE << 16, (uint64_t)OVERLAY_SIDE << 16 };
    if (plane_commit(card, overlay, props, values) || plane_framebuffer(card, overlay) != image.framebuffer_id)
        return fail("atomic overlay");
    struct drm_mode_closefb closefb = { .fb_id = image.framebuffer_id };
    struct drm_mode_fb_cmd2 query = { .fb_id = image.framebuffer_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_CLOSEFB, &closefb) || drm_ioctl(card, DRM_IOCTL_MODE_GETFB2, &query) ||
        !query.handles[0]) return fail("CLOSEFB of a shown overlay");
    struct drm_gem_close release = { query.handles[0], 0 };
    drm_ioctl(card, DRM_IOCTL_GEM_CLOSE, &release);
    props[2] = 0;
    values[0] = values[1] = 0;
    if (plane_commit(card, overlay, props, values) || plane_framebuffer(card, overlay) ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETFB2, &query) != -ENOENT) return fail("overlay framebuffer outlived its plane");
    dumb_buffer_destroy(card, &image);
    serial_log("[drm-test] atomic overlay and framebuffer lifetime passed\n");
    return 1;
}

/* A commit over two outputs is all or nothing: a bad second output leaves the first one as it was. */
static int cross_output_check(int card, uint32_t framebuffer_id) {
    uint32_t crtcs[2], connectors[2], encoders[2];
    struct drm_mode_card_res resources = {
        .crtc_id_ptr = (uint64_t)crtcs, .connector_id_ptr = (uint64_t)connectors, .encoder_id_ptr = (uint64_t)encoders,
        .count_crtcs = 2, .count_connectors = 2, .count_encoders = 2
    };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &resources)) return fail("resources for a cross-output commit");
    if (resources.count_crtcs < 2) return 1;
    uint32_t primary = plane_of_type(card, PRIMARY_PLANE_TYPE), shown = plane_framebuffer(card, primary);
    uint32_t ids[] = { primary, crtcs[1] }, counts[] = { 1, 1 };
    uint32_t props[] = { property_find(card, primary, "FB_ID").id, property_find(card, crtcs[1], "ACTIVE").id };
    uint64_t values[] = { framebuffer_id, 1 };
    struct drm_mode_atomic request = {
        DRM_MODE_ATOMIC_ALLOW_MODESET, 2, (uint64_t)ids, (uint64_t)counts, (uint64_t)props, (uint64_t)values, 0, 0
    };
    if (!primary || drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request) != -EINVAL || plane_framebuffer(card, primary) != shown)
        return fail("cross-output commit is not all or nothing");
    values[1] = 0;
    request.flags = DRM_MODE_ATOMIC_TEST_ONLY;
    if (drm_ioctl(card, DRM_IOCTL_MODE_ATOMIC, &request)) return fail("cross-output test commit");
    serial_log("[drm-test] cross-output atomic commit passed\n");
    return 1;
}

static int vblank_check(int card, uint32_t crtc_id) {
    if (!vblank_timing_check(card)) return 0;
    union drm_wait_vblank wait;
    wait.request.type = DRM_VBLANK_EVENT | DRM_VBLANK_RELATIVE;
    wait.request.sequence = 1;
    wait.request.signal = FLIP_USER_DATA;
    if (drm_ioctl(card, DRM_IOCTL_WAIT_VBLANK, &wait)) return fail("vblank event request");
    pollfd_t poll_entry = { card, POLLIN, 0 };
    struct drm_event_vblank event;
    if (sys_poll(&poll_entry, 1, POLL_TIMEOUT_MILLISECONDS) != 1 || sys_read(card, &event, sizeof(event)) != sizeof(event) ||
        event.user_data != FLIP_USER_DATA || event.crtc_id != crtc_id || event.base.type != DRM_EVENT_VBLANK)
        return fail("vblank event");
    serial_log("[drm-test] software vblank and async flip passed\n");
    return 1;
}

/* The legacy cursor ioctls, then the cursor plane through atomic commits (the virtio-gpu cursor queue in both drivers). */
static int cursor_check(int card, uint32_t crtc_id) {
    struct drm_mode_modeinfo size = { .hdisplay = 64, .vdisplay = 64 };
    dumb_buffer_t image;
    if (!dumb_buffer_create(card, &size, 0xffff0044U, &image)) return 0;
    struct drm_mode_cursor2 cursor = { DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE, crtc_id, 24, 24, 64, 64, image.handle, 4, 4 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_CURSOR2, &cursor)) return fail("cursor upload");
    struct drm_mode_cursor move = { .flags = DRM_MODE_CURSOR_MOVE, .crtc_id = crtc_id, .x = 50, .y = 55 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_CURSOR, &move)) return fail("cursor move");
    cursor.flags = DRM_MODE_CURSOR_BO;
    cursor.handle = 0;
    if (drm_ioctl(card, DRM_IOCTL_MODE_CURSOR2, &cursor)) return fail("cursor hide");
    dumb_buffer_destroy(card, &image);
    serial_log("[drm-test] cursor queue passed\n");
    return cursor_plane_check(card, crtc_id);
}

static int second_output_check(int card, uint32_t connector, uint32_t crtc_id) {
    int marker = (int)sys_open("/boot/kms-hotplug", 0);
    if (marker < 0) return 1;
    sys_close(marker);
    struct drm_mode_modeinfo modes[MODE_LIST_SIZE];
    mem_set(modes, 0, sizeof(modes));
    dumb_buffer_t image;
    for (unsigned phase = 0; phase < 2; phase++) {
        serial_log(phase ? "[drm-test] request second output 0 0\n" : "[drm-test] request second output 800 600\n");
        int changed = 0;
        for (unsigned attempt = 0; attempt < 120; attempt++) {
            struct drm_mode_get_connector query = {
                .connector_id = connector, .modes_ptr = (uint64_t)modes, .count_modes = MODE_LIST_SIZE
            };
            if (connector_get(card, &query)) return fail("hotplug probe");
            if (phase ? (!query.count_modes && query.connection == 2) :
                (query.count_modes && query.connection == DRM_MODE_CONNECTED && modes[0].hdisplay == 800 && modes[0].vdisplay == 600)) {
                changed = 1;
                break;
            }
            union drm_wait_vblank wait = { .request = { DRM_VBLANK_RELATIVE, 3, 0 } };
            if (drm_ioctl(card, DRM_IOCTL_WAIT_VBLANK, &wait)) return fail("hotplug poll");
        }
        if (!changed) return fail("hotplug timed out");
        if (!phase && (!dumb_buffer_create(card, &modes[0], 0x246810, &image) ||
            !crtc_set(card, crtc_id, image.framebuffer_id, &connector, &modes[0]))) return fail("secondary scanout");
        struct drm_mode_crtc state = { .crtc_id = crtc_id };
        if (drm_ioctl(card, DRM_IOCTL_MODE_GETCRTC, &state) || state.fb_id != (phase ? 0 : image.framebuffer_id))
            return fail("secondary CRTC state");
    }
    dumb_buffer_destroy(card, &image);
    serial_log("[drm-test] secondary hotplug passed\n");
    return 1;
}

/* Every head has its own connector, encoder and CRTC; the second one can be hot-plugged. */
static int multiple_outputs_check(int card, uint32_t crtc_id) {
    uint32_t crtcs[16], connectors[16], encoders[16];
    struct drm_mode_card_res all = {
        .crtc_id_ptr = (uint64_t)crtcs, .connector_id_ptr = (uint64_t)connectors,
        .encoder_id_ptr = (uint64_t)encoders, .count_crtcs = 16, .count_encoders = 16, .count_connectors = 16
    };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &all) || all.count_crtcs > 16 ||
        all.count_crtcs != all.count_connectors || all.count_crtcs != all.count_encoders) return fail("output counts");
    for (unsigned head = 1; head < all.count_crtcs; head++) {
        struct drm_mode_get_connector second = { .connector_id = connectors[head] };
        struct drm_mode_get_encoder encoder = { .encoder_id = encoders[head] };
        struct drm_mode_crtc other = { .crtc_id = crtcs[head] };
        if (drm_ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &second) ||
            drm_ioctl(card, DRM_IOCTL_MODE_GETENCODER, &encoder) || encoder.possible_crtcs != (1U << head) ||
            drm_ioctl(card, DRM_IOCTL_MODE_GETCRTC, &other) || other.crtc_id == crtc_id) return fail("second head");
    }
    if (!second_output_check(card, connectors[1], crtcs[1])) return 0;
    serial_log("[drm-test] multiple outputs passed\n");
    return 1;
}

/* kernel/drm's plane layout, formats and vblank timing; any driver's overlay plane and the virtio-gpu cursor. */
static int planes_check(const kms_setup_t *setup, kms_driver_t driver) {
    int card = setup->card;
    uint32_t crtc_id = setup->crtc_id;
    struct drm_set_client_cap atomic = { DRM_CLIENT_CAP_ATOMIC, 1 };
    int native = driver == DRIVER_FIRMWARE || driver == DRIVER_NATIVE_VIRTIO;
    if (!native && drm_ioctl(card, DRM_IOCTL_SET_CLIENT_CAP, &atomic)) return fail("atomic cap");
    if (native && !atomic_check(setup)) return 0;
    if ((native || plane_of_type(card, OVERLAY_PLANE_TYPE)) && !overlay_lifetime_check(card, crtc_id)) return 0;
    if (native && (!cross_output_check(card, setup->back->framebuffer_id) || !vblank_check(card, crtc_id))) return 0;
    return driver == DRIVER_NATIVE_VIRTIO || driver == DRIVER_LINUX_VIRTIO ? cursor_check(card, crtc_id) : 1;
}

static int output_find(int card, output_t *output) {
    mem_set(output, 0, sizeof(*output));
    struct drm_mode_card_res resources = {
        .crtc_id_ptr = (uint64_t)&output->crtc_id, .connector_id_ptr = (uint64_t)&output->connector_id,
        .encoder_id_ptr = (uint64_t)&output->encoder_id, .count_crtcs = 1, .count_connectors = 1, .count_encoders = 1,
    };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &resources)) return fail("MODE_GETRESOURCES");
    log_number("[drm-test] resources: crtcs=", resources.count_crtcs, "");
    log_number(" connectors=", resources.count_connectors, "");
    log_number(" encoders=", resources.count_encoders, "\n");
    output->crtc_count = resources.count_crtcs;
    struct drm_mode_get_connector connector = {
        .connector_id = output->connector_id, .modes_ptr = (uint64_t)output->modes, .count_modes = MODE_LIST_SIZE,
    };
    if (connector_get(card, &connector) || connector.count_modes == 0) return fail("MODE_GETCONNECTOR");
    struct drm_mode_get_encoder encoder = { .encoder_id = output->encoder_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETENCODER, &encoder)) return fail("MODE_GETENCODER");
    output->saved.crtc_id = output->crtc_id;
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETCRTC, &output->saved) || (output->saved.fb_id && !output->saved.mode_valid))
        return fail("MODE_GETCRTC");
    return 1;
}

static int modeset_test(int card, kms_driver_t driver) {
    output_t output;
    if (!output_find(card, &output)) return 0;
    uint32_t crtc_id = output.crtc_id, connector_id = output.connector_id;
    struct drm_mode_modeinfo *modes = output.modes;
    struct drm_mode_crtc saved = output.saved;
    if (output.crtc_count > 1 && !multiple_outputs_check(card, crtc_id)) return 0;
    dumb_buffer_t front, back;
    if (!dumb_buffer_create(card, &modes[0], 0x00203060, &front) || !dumb_buffer_create(card, &modes[0], 0x00602030, &back))
        return 0;
    if (!crtc_set(card, crtc_id, front.framebuffer_id, &connector_id, &modes[0])) return fail("MODE_SETCRTC");
    struct drm_mode_fb_dirty_cmd dirty = { front.framebuffer_id, 0, 0, 0, 0 };
    if (drm_ioctl(card, DRM_IOCTL_MODE_DIRTYFB, &dirty)) return fail("MODE_DIRTYFB");
    log_number("[drm-test] dumb buffer ", modes[0].hdisplay, "x");
    log_number("", modes[0].vdisplay, " scanned out\n");
    kms_setup_t setup = { card, crtc_id, connector_id, &modes[0], &front, &back };
    if (!planes_check(&setup, driver)) return 0;
    if (!page_flip_check(card, crtc_id, back.framebuffer_id)) return 0;

    struct drm_mode_closefb closefb = { .fb_id = back.framebuffer_id };
    struct drm_mode_fb_cmd2 retired = { .fb_id = back.framebuffer_id };
    if (drm_ioctl(card, DRM_IOCTL_MODE_CLOSEFB, &closefb) ||
        drm_ioctl(card, DRM_IOCTL_MODE_CLOSEFB, &closefb) != -ENOENT ||
        drm_ioctl(card, DRM_IOCTL_MODE_GETFB2, &retired) || !retired.handles[0]) return fail("CLOSEFB retention");
    struct drm_gem_close release = { retired.handles[0], 0 };
    if (drm_ioctl(card, DRM_IOCTL_GEM_CLOSE, &release)) return fail("retired handle close");
    if (!crtc_set(card, crtc_id, saved.fb_id, &connector_id, &saved.mode)) return fail("restore MODE_SETCRTC");
    if (drm_ioctl(card, DRM_IOCTL_MODE_GETFB2, &retired) != -ENOENT) return fail("CLOSEFB retirement");
    serial_log("[drm-test] CLOSEFB lifetime passed\n");
    dumb_buffer_destroy(card, &front);
    dumb_buffer_destroy(card, &back);
    serial_log("[drm-test] KMS test passed, console restored\n");
    return 1;
}

/* Through PRIME the second file gets its own handle to the same object, with the same fake offset (Linux drm_prime.c). */
static int prime_share_check(int card, int other, uint32_t handle, uint64_t offset) {
    struct drm_prime_handle export = { handle, DRM_CLOEXEC | DRM_RDWR, -1 };
    if (drm_ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &export)) return fail("PRIME_HANDLE_TO_FD");
    struct drm_prime_handle import = { 0, 0, export.fd };
    int64_t result = drm_ioctl(other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import);
    sys_close(export.fd);
    if (result) return fail("PRIME_FD_TO_HANDLE in a second file");
    struct drm_mode_map_dumb map = { import.handle, 0, 0 };
    if (drm_ioctl(other, DRM_IOCTL_MODE_MAP_DUMB, &map) || map.offset != offset) return fail("MAP_DUMB of an imported buffer");
    uint32_t *pixels = (uint32_t *)sys_mmap(NULL, DRM_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, other, (int64_t)offset);
    if ((int64_t)pixels < 0 || pixels[0] != ISOLATION_PATTERN) return fail("mmap of an imported buffer");
    sys_munmap(pixels, DRM_PAGE_SIZE);
    struct drm_gem_close close = { import.handle, 0 };
    return drm_ioctl(other, DRM_IOCTL_GEM_CLOSE, &close) == 0 ? 1 : fail("GEM_CLOSE of an imported buffer");
}

/* The display card scans out the imported buffer (its blit maps it through the dma-buf); the dma-buf maps the render card's pages. */
static int offload_scanout_check(int display, const output_t *output, const dumb_buffer_t *rendered, const struct drm_prime_handle *import) {
    const struct drm_mode_modeinfo *mode = &output->modes[0];
    struct drm_mode_fb_cmd framebuffer = { 0, mode->hdisplay, mode->vdisplay, rendered->pitch, BYTES_PER_PIXEL * 8, COLOR_DEPTH, import->handle };
    if (drm_ioctl(display, DRM_IOCTL_MODE_ADDFB, &framebuffer)) return fail("ADDFB of the imported buffer");
    uint32_t connector_id = output->connector_id;
    int passed = crtc_set(display, output->crtc_id, framebuffer.fb_id, &connector_id, mode) ? 1 : fail("SETCRTC of the imported buffer");
    uint32_t *pixels = passed ? (uint32_t *)sys_mmap(NULL, rendered->size, PROT_READ, MAP_SHARED, import->fd, 0) : NULL;
    if ((int64_t)pixels < 0) {
        pixels = NULL;
        passed = fail("mmap of the dma-buf");
    }
    rendered->pixels[1] = PRIME_PATTERN;   // drawn after the import: both cards see one set of pages
    if (pixels && (pixels[0] != rendered->pixels[0] || pixels[1] != PRIME_PATTERN)) passed = fail("the dma-buf mapping shows other pixels");
    if (pixels) sys_munmap(pixels, rendered->size);
    connector_id = output->connector_id;
    if (!crtc_set(display, output->crtc_id, output->saved.fb_id, &connector_id, &output->saved.mode)) passed = fail("restore SETCRTC");
    drm_ioctl(display, DRM_IOCTL_MODE_RMFB, &framebuffer.fb_id);
    return passed;
}

/* PRIME render offload as on a hybrid laptop: the render card's buffer goes through a dma-buf to the display card. */
static int offload_check(int render, int display) {
    output_t output;
    dumb_buffer_t rendered;
    if (!output_find(display, &output) || !dumb_buffer_create(render, &output.modes[0], 0x00406080, &rendered)) return 0;
    struct drm_prime_handle export = { rendered.handle, DRM_CLOEXEC | DRM_RDWR, -1 };
    struct drm_prime_handle import = { 0, 0, -1 };
    int passed = drm_ioctl(render, DRM_IOCTL_PRIME_HANDLE_TO_FD, &export) == 0 ? 1 : fail("PRIME_HANDLE_TO_FD on the render card");
    import.fd = export.fd;
    if (passed && drm_ioctl(display, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import)) passed = fail("PRIME_FD_TO_HANDLE on the display card");
    if (passed) passed = offload_scanout_check(display, &output, &rendered, &import);
    struct drm_gem_close close = { import.handle, 0 };
    if (import.handle) drm_ioctl(display, DRM_IOCTL_GEM_CLOSE, &close);
    if (export.fd >= 0) sys_close(export.fd);
    dumb_buffer_destroy(render, &rendered);
    if (passed) serial_log("[drm-test] PRIME offload: cirrus-qemu scanned out a buffer virtio_gpu rendered\n");
    return passed;
}

/* card0 and card1 are virtio_gpu and cirrus-qemu in either order (the order their drivers registered). */
static void offload_test(int card, kms_driver_t driver) {
    int other = (int)sys_open("/dev/dri/card1", O_RDWR);
    if (other < 0) return;
    kms_driver_t other_driver = version_check(other, 1);
    if (driver == DRIVER_LINUX_VIRTIO && other_driver == DRIVER_LINUX_CIRRUS) offload_check(card, other);
    else if (driver == DRIVER_LINUX_CIRRUS && other_driver == DRIVER_LINUX_VIRTIO) offload_check(other, card);
    else fail("a second card that is not the other one of virtio_gpu and cirrus-qemu");
    sys_close(other);
}

/* Each open file is its own DRM client (GFX-1, REV-4): a second one can neither map nor name the first one's buffer. */
static int foreign_access_check(int card, int other, uint32_t handle, uint64_t offset) {
    struct drm_mode_map_dumb map = { handle, 0, 0 };
    if (drm_ioctl(other, DRM_IOCTL_MODE_MAP_DUMB, &map) != -ENOENT) return fail("MAP_DUMB of a foreign handle is not ENOENT");
    if ((int64_t)sys_mmap(NULL, DRM_PAGE_SIZE, PROT_READ, MAP_SHARED, other, (int64_t)offset) != -EACCES)
        return fail("mmap of a foreign buffer is not EACCES");
    struct drm_gem_close close = { handle, 0 };
    if (drm_ioctl(other, DRM_IOCTL_GEM_CLOSE, &close) != -EINVAL) return fail("GEM_CLOSE of a foreign handle is not EINVAL");
    return prime_share_check(card, other, handle, offset);
}

/* GFX-1: only the master modesets, and master moves only after its holder drops it (Linux drm_auth.c). */
static int master_check(int card, int other) {
    struct drm_mode_crtc crtc;
    mem_set(&crtc, 0, sizeof(crtc));
    if (drm_ioctl(other, DRM_IOCTL_MODE_SETCRTC, &crtc) != -EACCES) return fail("SETCRTC from a non-master is not EACCES");
    if (drm_ioctl(other, DRM_IOCTL_SET_MASTER, NULL) != -EBUSY) return fail("SET_MASTER while another file is master is not EBUSY");
    if (drm_ioctl(card, DRM_IOCTL_DROP_MASTER, NULL) || drm_ioctl(other, DRM_IOCTL_SET_MASTER, NULL) ||
        drm_ioctl(other, DRM_IOCTL_DROP_MASTER, NULL) || drm_ioctl(card, DRM_IOCTL_SET_MASTER, NULL))
        return fail("DRM master hand-over");
    serial_log("[drm-test] only the DRM master modesets, master moves after DROP_MASTER\n");
    return 1;
}

/* GFX-1: the master authenticates a GET_MAGIC token once (Linux drm_authmagic); leases are not supported. */
static int authentication_check(int card, int other) {
    struct drm_auth auth = { 0 };
    if (drm_ioctl(other, DRM_IOCTL_GET_MAGIC, &auth) || !auth.magic) return fail("GET_MAGIC");
    if (drm_ioctl(other, DRM_IOCTL_AUTH_MAGIC, &auth) != -EACCES) return fail("AUTH_MAGIC from a non-master is not EACCES");
    if (drm_ioctl(card, DRM_IOCTL_AUTH_MAGIC, &auth)) return fail("AUTH_MAGIC");
    if (drm_ioctl(card, DRM_IOCTL_AUTH_MAGIC, &auth) != -EINVAL) return fail("AUTH_MAGIC of a used token is not EINVAL");
    struct drm_mode_create_lease lease;
    mem_set(&lease, 0, sizeof(lease));
    if (drm_ioctl(card, DRM_IOCTL_MODE_CREATE_LEASE, &lease) != -EOPNOTSUPP) return fail("CREATE_LEASE is not EOPNOTSUPP");
    serial_log("[drm-test] the master authenticates a GET_MAGIC token once, leases are refused\n");
    return 1;
}

static int isolation_check(int card) {
    struct drm_mode_create_dumb create;
    mem_set(&create, 0, sizeof(create));
    create.width = create.height = TEXTURE_SIZE;
    create.bpp = BYTES_PER_PIXEL * 8;
    if (drm_ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create)) return fail("MODE_CREATE_DUMB (isolation)");
    struct drm_mode_map_dumb map = { create.handle, 0, 0 };
    uint32_t *pixels = drm_ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ? (uint32_t *)-1
        : (uint32_t *)sys_mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (int64_t)map.offset);
    int other = (int)sys_open("/dev/dri/card0", O_RDWR);
    int passed = (int64_t)pixels >= 0 && other >= 0;
    if (passed) {
        pixels[0] = ISOLATION_PATTERN;
        passed = foreign_access_check(card, other, create.handle, map.offset) && master_check(card, other) &&
                 authentication_check(card, other);
    } else {
        fail("map or second open (isolation)");
    }
    if ((int64_t)pixels >= 0) sys_munmap(pixels, create.size);
    if (other >= 0) sys_close(other);
    struct drm_mode_destroy_dumb destroy = { create.handle };
    drm_ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    if (passed) serial_log("[drm-test] a second client cannot map or close the first one's buffer, PRIME shares it\n");
    return passed;
}

static int dumb_create(int card, uint32_t side, struct drm_mode_create_dumb *create) {
    mem_set(create, 0, sizeof(*create));
    create->width = create->height = side;
    create->bpp = BYTES_PER_PIXEL * 8;
    return drm_ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, create) == 0;
}

/* REV-23: handle tables grow with use; closing the file frees every object at once. */
static int many_objects_check(void) {
    int card = (int)sys_open("/dev/dri/card0", O_RDWR);
    if (card < 0) return fail("open card0 (many objects)");
    struct drm_mode_create_dumb create;
    uint32_t created = 0;
    while (created < MANY_OBJECTS && dumb_create(card, SMALL_DUMB_SIDE, &create)) created++;
    sys_close(card);
    if (created < MANY_OBJECTS) return fail("10000 buffer objects in one file");
    log_number("[drm-test] ", created, " buffer objects in one file, released on close\n");
    return 1;
}

/* A buffer larger than one 2 MiB run: first, middle and last pages written through one mapping and read back. */
static int large_buffer_check(int card) {
    struct drm_mode_create_dumb create;
    if (!dumb_create(card, LARGE_DUMB_SIDE, &create)) return fail("MODE_CREATE_DUMB (64 MiB)");
    struct drm_mode_map_dumb map = { create.handle, 0, 0 };
    uint32_t *pixels = drm_ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ? (uint32_t *)-1
        : (uint32_t *)sys_mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (int64_t)map.offset);
    int passed = (int64_t)pixels >= 0;
    uint64_t last = create.size / BYTES_PER_PIXEL - 1;
    if (passed) {
        pixels[0] = ISOLATION_PATTERN;
        pixels[last / 2] = ISOLATION_PATTERN + 1;
        pixels[last] = ISOLATION_PATTERN + 2;
        passed = pixels[0] == ISOLATION_PATTERN && pixels[last / 2] == ISOLATION_PATTERN + 1 && pixels[last] == ISOLATION_PATTERN + 2;
        sys_munmap(pixels, create.size);
    }
    struct drm_mode_destroy_dumb destroy = { create.handle };
    drm_ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    if (!passed) return fail("64 MiB buffer mapped across its runs");
    serial_log("[drm-test] 64 MiB buffer in scatter-gather runs mapped and written\n");
    return 1;
}

static int parameter_get(int render, uint64_t parameter, int *value) {
    struct drm_virtgpu_getparam request = { parameter, (uint64_t)value };
    return drm_ioctl(render, DRM_IOCTL_VIRTGPU_GETPARAM, &request) == 0;
}

static int capset_check(int render, int capset_mask) {
    uint32_t capset_id = (capset_mask & (1 << VIRTIO_GPU_CAPSET_VIRGL2)) ? VIRTIO_GPU_CAPSET_VIRGL2 : VIRTIO_GPU_CAPSET_VIRGL;
    uint32_t data[CAPSET_PROBE_SIZE / sizeof(uint32_t)];
    struct drm_virtgpu_get_caps request = { capset_id, 0, (uint64_t)data, sizeof(data), 0 };
    if (drm_ioctl(render, DRM_IOCTL_VIRTGPU_GET_CAPS, &request)) return fail("VIRTGPU_GET_CAPS");
    log_number("[drm-test] capset ", capset_id, "");
    log_number(" read, max_version=", data[0], "\n");
    return 1;
}

static int virgl_submit_check(int render, uint32_t handle) {
    uint32_t commands[1] = { VIRGL_CCMD_NOP };
    struct drm_virtgpu_execbuffer execbuffer;
    mem_set(&execbuffer, 0, sizeof(execbuffer));
    execbuffer.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
    execbuffer.size = sizeof(commands);
    execbuffer.command = (uint64_t)commands;
    execbuffer.bo_handles = (uint64_t)&handle;
    execbuffer.num_bo_handles = 1;
    execbuffer.fence_fd = -1;
    if (drm_ioctl(render, DRM_IOCTL_VIRTGPU_EXECBUFFER, &execbuffer)) return fail("VIRTGPU_EXECBUFFER");
    pollfd_t poll_entry = { execbuffer.fence_fd, POLLIN, 0 };
    if (sys_poll(&poll_entry, 1, POLL_TIMEOUT_MILLISECONDS) != 1) return fail("out-fence poll");
    sys_close(execbuffer.fence_fd);
    struct drm_virtgpu_3d_transfer_to_host transfer;
    mem_set(&transfer, 0, sizeof(transfer));
    transfer.bo_handle = handle;
    transfer.box.w = transfer.box.h = TEXTURE_SIZE;
    transfer.box.d = 1;
    if (drm_ioctl(render, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &transfer)) return fail("VIRTGPU_TRANSFER_TO_HOST");
    struct drm_virtgpu_3d_wait wait = { handle, 0 };
    if (drm_ioctl(render, DRM_IOCTL_VIRTGPU_WAIT, &wait)) return fail("VIRTGPU_WAIT");
    serial_log("[drm-test] virgl fenced execbuffer + transfer passed\n");
    return 1;
}

static int render_test(void) {
    int render = (int)sys_open("/dev/dri/renderD128", O_RDWR);
    if (render < 0) return fail("open /dev/dri/renderD128");
    int has_3d = 0, capset_mask = 0;
    if (!parameter_get(render, VIRTGPU_PARAM_3D_FEATURES, &has_3d)) { sys_close(render); return fail("VIRTGPU_GETPARAM"); }
    if (!has_3d) {
        serial_log("[drm-test] virgl not available, 3D skipped\n");
        sys_close(render);
        return 1;
    }
    parameter_get(render, VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs, &capset_mask);
    struct drm_virtgpu_resource_create create;
    mem_set(&create, 0, sizeof(create));
    create.target = PIPE_TEXTURE_2D;
    create.format = VIRGL_FORMAT_B8G8R8X8;
    create.bind = VIRGL_BIND_RENDER_TARGET;
    create.width = create.height = TEXTURE_SIZE;
    create.depth = create.array_size = 1;
    create.size = TEXTURE_SIZE * TEXTURE_SIZE * BYTES_PER_PIXEL;
    int passed = capset_check(render, capset_mask);
    if (passed && drm_ioctl(render, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &create)) passed = fail("VIRTGPU_RESOURCE_CREATE");
    if (passed) {
        log_number("[drm-test] virgl resource ", create.res_handle, " created\n");
        passed = virgl_submit_check(render, create.bo_handle);
        struct drm_gem_close close = { create.bo_handle, 0 };
        drm_ioctl(render, DRM_IOCTL_GEM_CLOSE, &close);
    }
    sys_close(render);
    return passed;
}

/* ── Race check: threads of one process share the card file (docs/drivers/graphics.md, "Locking") ── */

typedef struct {
    int card;
    uint32_t pattern;
    int passed;
} race_worker_t;

static race_worker_t race_workers[RACE_THREADS];
static uint8_t race_stacks[RACE_THREADS][RACE_STACK_BYTES] __attribute__((aligned(16)));
static int race_running;

/* A thread on its own stack: it runs entry(argument), then exits alone (SYS_exit, not exit_group). */
static int64_t thread_start(void (*entry)(void *), void *argument, uint8_t *stack_top) {
    register void (*entry_register)(void *) __asm__("r12") = entry;
    register void *argument_register __asm__("r13") = argument;
    register int64_t zero_r10 __asm__("r10") = 0;
    register int64_t zero_r8 __asm__("r8") = 0;
    int64_t result = SYS_clone;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "xor %%ebp, %%ebp\n\t"
                     "mov %%r13, %%rdi\n\t"
                     "call *%%r12\n\t"
                     "mov $60, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "1:"
                     : "+a"(result)
                     : "D"(CLONE_THREAD_FLAGS), "S"(stack_top), "d"(0), "r"(zero_r10), "r"(zero_r8),
                       "r"(entry_register), "r"(argument_register)
                     : "rcx", "r11", "memory");
    return result;
}

/* One buffer's life: create, map and fill, PRIME out and back in (same handle), a core ioctl, verify, close. */
static int race_round(int card, uint32_t pattern) {
    struct drm_mode_create_dumb create;
    if (!dumb_create(card, SMALL_DUMB_SIDE, &create)) return 0;
    struct drm_mode_map_dumb map = { create.handle, 0, 0 };
    uint32_t *pixels = drm_ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) ? (uint32_t *)-1
        : (uint32_t *)sys_mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (int64_t)map.offset);
    int passed = (int64_t)pixels >= 0;
    uint64_t words = create.size / BYTES_PER_PIXEL;
    for (uint64_t index = 0; passed && index < words; index++) pixels[index] = pattern + (uint32_t)index;
    struct drm_prime_handle export = { create.handle, DRM_CLOEXEC | DRM_RDWR, -1 };
    passed = passed && !drm_ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &export);
    struct drm_prime_handle import = { 0, 0, export.fd };
    passed = passed && !drm_ioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &import) && import.handle == create.handle;
    if (export.fd >= 0) sys_close(export.fd);
    struct drm_get_cap capability = { DRM_CAP_DUMB_BUFFER, 0 };
    passed = passed && !drm_ioctl(card, DRM_IOCTL_GET_CAP, &capability) && capability.value == 1;
    for (uint64_t index = 0; passed && index < words; index++) passed = pixels[index] == pattern + (uint32_t)index;
    if ((int64_t)pixels >= 0) sys_munmap(pixels, create.size);
    struct drm_mode_destroy_dumb destroy = { create.handle };
    return drm_ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0 && passed;
}

static void race_worker(void *argument) {
    race_worker_t *worker = argument;
    worker->passed = 1;
    for (uint32_t round = 0; round < RACE_ROUNDS && worker->passed; round++)
        worker->passed = race_round(worker->card, worker->pattern + round * SMALL_DUMB_SIDE * SMALL_DUMB_SIDE);
    __atomic_sub_fetch(&race_running, 1, __ATOMIC_RELEASE);
    sc3(SYS_futex, &race_running, FUTEX_WAKE, 1);
}

/* KLOCK-1 stage 7: DRM ioctls run without the kernel lock, so threads really meet in the handle and object tables. */
static int race_check(int card) {
    __atomic_store_n(&race_running, RACE_THREADS, __ATOMIC_RELEASE);
    for (int index = 0; index < RACE_THREADS; index++) {
        race_workers[index] = (race_worker_t){ card, (uint32_t)index * RACE_PATTERN_STRIDE, 0 };
        if (thread_start(race_worker, &race_workers[index], race_stacks[index] + RACE_STACK_BYTES) < 0) {
            __atomic_sub_fetch(&race_running, RACE_THREADS - index, __ATOMIC_RELEASE);
            break;
        }
    }
    int running;
    while ((running = __atomic_load_n(&race_running, __ATOMIC_ACQUIRE)) != 0) sc4(SYS_futex, &race_running, FUTEX_WAIT, running, NULL);
    for (int index = 0; index < RACE_THREADS; index++)
        if (!race_workers[index].passed) return fail("4 threads racing GEM create, map, PRIME and close");
    serial_log("[drm-test] 4 threads raced GEM create, map, PRIME and close on one file, contents intact\n");
    return 1;
}

static int text_contains(const char *text, const char *word) {
    for (; *text; text++) {
        const char *left = text, *right = word;
        while (*right && *left == *right) { left++; right++; }
        if (!*right) return 1;
    }
    return 0;
}

static int linux_graphics(void) {
    char command_line[COMMAND_LINE_SIZE];
    int file = (int)sys_open("/proc/cmdline", 0);
    int64_t length = file >= 0 ? sys_read(file, command_line, sizeof(command_line) - 1) : -1;
    if (file >= 0) sys_close(file);
    if (length < 0) return 0;
    command_line[length] = '\0';
    return text_contains(command_line, "ocarina.drm=linux");
}

void drm_test_main(void) {
    int card = (int)sys_open("/dev/dri/card0", O_RDWR);
    if (card < 0) {
        serial_log("[drm-test] no /dev/dri/card0, skipped\n");
        return;
    }
    kms_driver_t driver = version_check(card, linux_graphics());
    if (driver == DRIVER_FIRMWARE) {
        int marker = (int)sys_open("/boot/graphics_runtime", 0);
        if (marker < 0) marker = (int)sys_open("/boot/kms-test", 0);
        if (marker >= 0) {
            sys_close(marker);
            if (modeset_test(card, DRIVER_FIRMWARE)) serial_log("[drm-test] firmware KMS passed\n");
        }
        sys_close(card);
        return;
    }
    if (driver == DRIVER_LINUX_VIRTIO || driver == DRIVER_LINUX_BOCHS || driver == DRIVER_LINUX_CIRRUS) {
        if (modeset_test(card, driver) && driver == DRIVER_LINUX_VIRTIO) race_check(card);
        offload_test(card, driver);
        sys_close(card);
        return;
    }
    int passed = driver == DRIVER_NATIVE_VIRTIO && modeset_test(card, DRIVER_NATIVE_VIRTIO) && isolation_check(card) && large_buffer_check(card) &&
                 many_objects_check() && race_check(card);
    sys_close(card);
    if (passed && render_test()) serial_log("[drm-test] all checks passed\n");
}
