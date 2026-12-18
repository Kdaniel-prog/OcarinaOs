/* distribution/desktop/toolkit/window.c — the toolkit window: Wayland globals, xdg_toplevel, shm buffers, frame pacing, event loop. */
#include "toolkit_private.h"
#include "xdg-shell-client-protocol.h"
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define COMPOSITOR_VERSION 4u
#define SHM_VERSION        1u
#define WM_BASE_VERSION    2u
#define SEAT_VERSION       5u
#define DEFAULT_WIDTH      1024
#define DEFAULT_HEIGHT     720
#define DEFAULT_SCALE      1.25f
#define BYTES_PER_PIXEL    4
#define MINIMUM_FULLSCREEN_WIDTH 1280.0f   /* logical pixels the mockups need; narrower screens get a smaller scale */

static uint32_t version_limit(uint32_t offered, uint32_t wanted) {
    return offered < wanted ? offered : wanted;
}

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    toolkit_window_t *window = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0)
        window->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, version_limit(version, COMPOSITOR_VERSION));
    else if (strcmp(interface, wl_shm_interface.name) == 0)
        window->shm = wl_registry_bind(registry, name, &wl_shm_interface, version_limit(version, SHM_VERSION));
    else if (strcmp(interface, xdg_wm_base_interface.name) == 0)
        window->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, version_limit(version, WM_BASE_VERSION));
    else if (strcmp(interface, wl_seat_interface.name) == 0 && !window->seat)
        window->seat = wl_registry_bind(registry, name, &wl_seat_interface, version_limit(version, SEAT_VERSION));
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;   /* the globals we use live as long as the compositor */
}

static const struct wl_registry_listener registry_listener = { registry_global, registry_global_remove };

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
    toolkit_window_t *window = data;
    xdg_surface_ack_configure(xdg_surface, serial);
    window->configured = 1;
    window->redraw_requested = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = { xdg_surface_configure };

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width, int32_t height, struct wl_array *states) {
    toolkit_window_t *window = data;
    (void)toplevel; (void)states;
    if (width > 0 && height > 0) { window->width = width; window->height = height; }
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
    toolkit_window_t *window = data;
    (void)toplevel;
    window->closed = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close };

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
    toolkit_window_t *window = data;
    (void)time;
    wl_callback_destroy(callback);
    window->frame_callback = NULL;
}

static const struct wl_callback_listener frame_listener = { frame_done };

static void buffer_release(void *data, struct wl_buffer *buffer) {
    toolkit_buffer_t *slot = data;
    (void)buffer;
    slot->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

void toolkit_buffers_release(toolkit_buffers_t *buffers) {
    for (int index = 0; index < TOOLKIT_BUFFER_COUNT; index++) {
        toolkit_buffer_t *slot = &buffers->buffers[index];
        if (slot->buffer) wl_buffer_destroy(slot->buffer);
        if (slot->image) pixman_image_unref(slot->image);
        *slot = (toolkit_buffer_t){ 0 };
    }
    if (buffers->pool) wl_shm_pool_destroy(buffers->pool);
    if (buffers->memory) munmap(buffers->memory, buffers->size);
    *buffers = (toolkit_buffers_t){ 0 };
}

/* Both buffers live in one memfd; a new size replaces them. */
int toolkit_buffers_resize(toolkit_window_t *window, int width, int height) {
    toolkit_buffers_t *buffers = &window->buffers;
    if (buffers->pool && buffers->width == width && buffers->height == height) return 0;
    toolkit_buffers_release(buffers);
    int stride = width * BYTES_PER_PIXEL;
    size_t one = (size_t)stride * (size_t)height, size = one * TOOLKIT_BUFFER_COUNT;
    int descriptor = memfd_create("toolkit-buffers", MFD_CLOEXEC);
    if (descriptor < 0 || ftruncate(descriptor, (off_t)size) < 0) { if (descriptor >= 0) close(descriptor); return -1; }
    uint8_t *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    if (memory == MAP_FAILED) { close(descriptor); return -1; }
    *buffers = (toolkit_buffers_t){ wl_shm_create_pool(window->shm, descriptor, (int32_t)size), memory, size, width, height, { { 0 } } };
    close(descriptor);
    for (int index = 0; index < TOOLKIT_BUFFER_COUNT; index++) {
        toolkit_buffer_t *slot = &buffers->buffers[index];
        slot->buffer = wl_shm_pool_create_buffer(buffers->pool, (int32_t)(one * (size_t)index), width, height, stride, WL_SHM_FORMAT_ARGB8888);
        slot->image = pixman_image_create_bits(PIXMAN_a8r8g8b8, width, height, (uint32_t *)(memory + one * (size_t)index), stride);
        wl_buffer_add_listener(slot->buffer, &buffer_listener, slot);
    }
    return 0;
}

toolkit_buffer_t *toolkit_buffers_free_one(toolkit_window_t *window) {
    for (int index = 0; index < TOOLKIT_BUFFER_COUNT; index++)
        if (!window->buffers.buffers[index].busy) return &window->buffers.buffers[index];
    return NULL;
}

static float effective_scale(const toolkit_window_t *window) {
    float scale = window->options.scale, fitting = (float)window->width / MINIMUM_FULLSCREEN_WIDTH;
    if (!window->options.fullscreen || scale <= fitting) return scale;
    return fitting > 1 ? fitting : 1;
}

/* One frame: draw into a free buffer, attach, and ask to hear when the compositor shows it. */
static void window_draw(toolkit_window_t *window) {
    if (toolkit_buffers_resize(window, window->width, window->height) < 0) { window->closed = 1; return; }
    toolkit_buffer_t *buffer = toolkit_buffers_free_one(window);
    if (!buffer) return;   /* the release event wakes the loop again */
    float scale = window->scale = effective_scale(window);
    toolkit_canvas_t canvas = { .image = buffer->image, .scale = scale, .width = (float)window->width / scale,
                                .height = (float)window->height / scale, .window = window };
    pixman_image_composite32(PIXMAN_OP_CLEAR, buffer->image, NULL, buffer->image, 0, 0, 0, 0, 0, 0, window->width, window->height);
    window->redraw_requested = 0;
    toolkit_interaction_frame_begin(&window->interaction);
    window->options.handlers.draw(&canvas, window->options.handlers.context);
    toolkit_canvas_clip(&canvas, NULL);
    toolkit_dropdown_list_draw(&canvas);
    toolkit_interaction_frame_end(window);
    wl_surface_attach(window->surface, buffer->buffer, 0, 0);
    wl_surface_damage_buffer(window->surface, 0, 0, window->width, window->height);
    window->frame_callback = wl_surface_frame(window->surface);
    wl_callback_add_listener(window->frame_callback, &frame_listener, window);
    wl_surface_commit(window->surface);
    buffer->busy = 1;
}

static int window_connect(toolkit_window_t *window) {
    window->display = wl_display_connect(NULL);
    if (!window->display) { fprintf(stderr, "[toolkit] cannot connect to the compositor\n"); return -1; }
    window->registry = wl_display_get_registry(window->display);
    wl_registry_add_listener(window->registry, &registry_listener, window);
    wl_display_roundtrip(window->display);
    if (!window->compositor || !window->shm || !window->wm_base) { fprintf(stderr, "[toolkit] compositor globals missing\n"); return -1; }
    xdg_wm_base_add_listener(window->wm_base, &wm_base_listener, window);
    return window->seat ? toolkit_input_initialize(window) : 0;
}

toolkit_window_t *toolkit_window_create(const toolkit_window_options_t *options) {
    toolkit_window_t *window = calloc(1, sizeof(*window));
    if (!window) return NULL;
    window->options = *options;
    if (window->options.scale <= 0) window->options.scale = DEFAULT_SCALE;
    window->scale = window->options.scale;
    window->width = (int)(DEFAULT_WIDTH * window->options.scale);
    window->height = (int)(DEFAULT_HEIGHT * window->options.scale);
    window->input.repeat_timer = -1;
    toolkit_interaction_reset(&window->interaction);
    window->dropdown = (toolkit_dropdown_state_t){ .owner = TOOLKIT_NO_REGION, .changed = TOOLKIT_NO_REGION };
    window->icons = icon_library_open(ICON_PACK_PATH);
    window->text = toolkit_text_engine_open(TOOLKIT_FONT_PATH);
    if (!window->icons) fprintf(stderr, "[toolkit] no icons: %s is missing or damaged\n", ICON_PACK_PATH);
    if (!window->text) fprintf(stderr, "[toolkit] no text: %s is missing or damaged\n", TOOLKIT_FONT_PATH);
    if (window_connect(window) < 0) {
        if (window->display) wl_display_disconnect(window->display);
        free(window);
        return NULL;
    }
    window->surface = wl_compositor_create_surface(window->compositor);
    window->xdg_surface = xdg_wm_base_get_xdg_surface(window->wm_base, window->surface);
    xdg_surface_add_listener(window->xdg_surface, &xdg_surface_listener, window);
    window->toplevel = xdg_surface_get_toplevel(window->xdg_surface);
    xdg_toplevel_add_listener(window->toplevel, &toplevel_listener, window);
    xdg_toplevel_set_title(window->toplevel, options->title);
    if (options->fullscreen) xdg_toplevel_set_fullscreen(window->toplevel, NULL);
    wl_surface_commit(window->surface);
    return window;
}

/* Sleeps until the compositor sends something or the held key repeats; no other wake-ups. */
static int window_wait(toolkit_window_t *window) {
    if (wl_display_prepare_read(window->display) != 0) return 0;
    wl_display_flush(window->display);
    struct pollfd sources[] = {
        { wl_display_get_fd(window->display), POLLIN, 0 },
        { window->input.repeat_timer, POLLIN, 0 },
    };
    if (poll(sources, sizeof(sources) / sizeof(sources[0]), -1) < 0) { wl_display_cancel_read(window->display); return 0; }
    if (sources[0].revents & POLLIN) { if (wl_display_read_events(window->display) < 0) return -1; }
    else wl_display_cancel_read(window->display);
    if (sources[1].revents & POLLIN) toolkit_input_repeat(window);
    return 0;
}

int toolkit_window_run(toolkit_window_t *window) {
    while (!window->closed) {
        if (wl_display_dispatch_pending(window->display) < 0) return -1;
        if (window->redraw_requested && window->configured && !window->frame_callback) window_draw(window);
        if (window_wait(window) < 0) return -1;
    }
    return 0;
}

float toolkit_canvas_width(const toolkit_canvas_t *canvas) {
    return canvas->width;
}

float toolkit_canvas_height(const toolkit_canvas_t *canvas) {
    return canvas->height;
}

void toolkit_canvas_clip(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    canvas->clipped = area != NULL;
    if (!area) { pixman_image_set_clip_region32(canvas->image, NULL); return; }
    canvas->clip = *area;
    pixman_region32_t region;
    float scale = canvas->scale;
    pixman_region32_init_rect(&region, (int)lroundf(area->x * scale), (int)lroundf(area->y * scale),
                              (unsigned)lroundf(area->width * scale), (unsigned)lroundf(area->height * scale));
    pixman_image_set_clip_region32(canvas->image, &region);
    pixman_region32_fini(&region);
}
