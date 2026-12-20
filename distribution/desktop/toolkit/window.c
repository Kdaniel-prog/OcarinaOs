/* distribution/desktop/toolkit/window.c — the toolkit window: Wayland globals, xdg_toplevel, shm buffers, frame pacing, event loop. */
#include "toolkit_private.h"
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define COMPOSITOR_VERSION 4u
#define SHM_VERSION        1u
#define WM_BASE_VERSION    2u
#define SEAT_VERSION       5u
#define LAYER_SHELL_VERSION 4u
#define OUTPUT_VERSION     2u
#define DEFAULT_WIDTH      1024
#define DEFAULT_HEIGHT     720
#define DEFAULT_SCALE      1.25f
#define DEFAULT_VOICE_LANGUAGE "en"
#define DEFAULT_VOICE_VARIANT  "f1"
#define BYTES_PER_PIXEL    4
#define MINIMUM_FULLSCREEN_WIDTH 1280.0f   /* logical pixels the mockups need; narrower screens get a smaller scale */
#define MILLISECONDS_PER_SECOND 1000
#define NANOSECONDS_PER_MILLISECOND 1000000L
#define HOVER_DAMAGE_PADDING 2.0f   /* logical pixels around a hovered region, for outlines drawn just outside it */

static uint32_t version_limit(uint32_t offered, uint32_t wanted) {
    return offered < wanted ? offered : wanted;
}

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y, int32_t width_millimetres, int32_t height_millimetres,
                            int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)width_millimetres; (void)height_millimetres; (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
    toolkit_window_t *window = data;
    (void)output; (void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    window->screen_width = width;
    window->screen_height = height;
    window->redraw_requested = 1;
}

static void output_done(void *data, struct wl_output *output) {
    (void)data; (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor) {
    (void)data; (void)output; (void)factor;   /* the toolkit scales itself (options.scale) */
}

static const struct wl_output_listener output_listener = { .geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale };

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    toolkit_window_t *window = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0)
        window->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, version_limit(version, COMPOSITOR_VERSION));
    else if (strcmp(interface, wl_shm_interface.name) == 0)
        window->shm = wl_registry_bind(registry, name, &wl_shm_interface, version_limit(version, SHM_VERSION));
    else if (strcmp(interface, xdg_wm_base_interface.name) == 0)
        window->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, version_limit(version, WM_BASE_VERSION));
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0 && window->options.layer)
        window->layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, version_limit(version, LAYER_SHELL_VERSION));
    else if (strcmp(interface, wl_output_interface.name) == 0 && !window->output) {
        window->output = wl_registry_bind(registry, name, &wl_output_interface, version_limit(version, OUTPUT_VERSION));
        wl_output_add_listener(window->output, &output_listener, window);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !window->seat)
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
    (void)toplevel;
    if (width > 0 && height > 0) { window->width = width; window->height = height; }
    window->maximized = 0;
    uint32_t *state;
    wl_array_for_each(state, states)
        if (*state == XDG_TOPLEVEL_STATE_MAXIMIZED || *state == XDG_TOPLEVEL_STATE_TILED_LEFT) window->maximized = 1;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
    toolkit_window_t *window = data;
    (void)toplevel;
    window->closed = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close };

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *surface, uint32_t serial, uint32_t width, uint32_t height) {
    toolkit_window_t *window = data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    if (width > 0) window->width = (int)width;
    if (height > 0) window->height = (int)height;
    window->configured = 1;
    window->redraw_requested = 1;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *surface) {
    (void)surface;
    ((toolkit_window_t *)data)->closed = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = { .configure = layer_configure, .closed = layer_closed };

static int device_pixels(const toolkit_window_t *window, float logical) {
    return (int)lroundf(logical * window->options.scale);
}

/* The layer's size, zone and keyboard mode; applied by the next commit. */
static void layer_state_send(toolkit_window_t *window) {
    const toolkit_layer_t *layer = &window->layer;
    zwlr_layer_surface_v1_set_anchor(window->layer_surface, layer->anchor);
    zwlr_layer_surface_v1_set_size(window->layer_surface, (uint32_t)device_pixels(window, layer->width), (uint32_t)device_pixels(window, layer->height));
    zwlr_layer_surface_v1_set_exclusive_zone(window->layer_surface, layer->exclusive_zone < 0 ? -1 : device_pixels(window, layer->exclusive_zone));
    zwlr_layer_surface_v1_set_keyboard_interactivity(window->layer_surface, (uint32_t)layer->keyboard);
}

void toolkit_window_set_layer_size(toolkit_window_t *window, float width, float height) {
    if (!window->layer_surface || (width == window->layer.width && height == window->layer.height)) return;
    window->layer.width = width;
    window->layer.height = height;
    layer_state_send(window);
    wl_surface_commit(window->surface);
}

void toolkit_window_set_keyboard(toolkit_window_t *window, toolkit_keyboard_t keyboard) {
    if (!window->layer_surface || keyboard == window->layer.keyboard) return;
    window->layer.keyboard = keyboard;
    layer_state_send(window);
    wl_surface_commit(window->surface);
}

void toolkit_input_area(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    toolkit_window_t *window = canvas->window;
    if (window->input_area_count < TOOLKIT_INPUT_AREA_LIMIT) window->input_areas[window->input_area_count++] = *area;
}

/* The areas of this frame become the surface's input region when they differ from the last frame's. */
static void input_region_apply(toolkit_window_t *window) {
    int count = window->input_area_count;
    window->input_area_count = 0;
    size_t bytes = sizeof(toolkit_rectangle_t) * (size_t)count;
    if (count == window->applied_area_count && memcmp(window->input_areas, window->applied_areas, bytes) == 0) return;
    memcpy(window->applied_areas, window->input_areas, bytes);
    window->applied_area_count = count;
    if (!count) { wl_surface_set_input_region(window->surface, NULL); return; }
    struct wl_region *region = wl_compositor_create_region(window->compositor);
    for (int index = 0; index < count; index++) {
        const toolkit_rectangle_t *area = &window->applied_areas[index];
        wl_region_add(region, (int32_t)lroundf(area->x * window->scale), (int32_t)lroundf(area->y * window->scale),
                      (int32_t)lroundf(area->width * window->scale), (int32_t)lroundf(area->height * window->scale));
    }
    wl_surface_set_input_region(window->surface, region);
    wl_region_destroy(region);
}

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
        pixman_region32_fini(&slot->stale);
        *slot = (toolkit_buffer_t){ 0 };
    }
    if (buffers->pool) wl_shm_pool_destroy(buffers->pool);
    if (buffers->memory) munmap(buffers->memory, buffers->size);
    *buffers = (toolkit_buffers_t){ 0 };
}

/* Both buffers live in one memfd; a new size replaces them and returns 1. */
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
        pixman_region32_init_rect(&slot->stale, 0, 0, (unsigned)width, (unsigned)height);
    }
    return 1;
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

/* The pointer is kept in logical pixels, so a new scale moves it to where the device pixel still is. */
static void pointer_rescale(toolkit_window_t *window, float scale) {
    toolkit_input_t *input = &window->input;
    if (input->pointer_x < 0) return;
    input->pointer_x *= window->scale / scale;
    input->pointer_y *= window->scale / scale;
}

void toolkit_window_set_scale(toolkit_window_t *window, float scale) {
    if (scale <= 0 || scale == window->options.scale) return;
    window->options.scale = scale;
    window->redraw_requested = 1;
}

void toolkit_window_set_high_contrast(toolkit_window_t *window, int on) {
    window->high_contrast = on != 0;
    window->redraw_requested = 1;
}

void toolkit_screen_size(const toolkit_window_t *window, float *width, float *height) {
    *width = (float)window->screen_width / window->scale;
    *height = (float)window->screen_height / window->scale;
}

struct wl_display *toolkit_window_display(const toolkit_window_t *window) {
    return window->display;
}

void toolkit_window_redraw(toolkit_window_t *window) {
    window->redraw_requested = 1;
}

void toolkit_window_damage(toolkit_window_t *window, const toolkit_rectangle_t *area) {
    float scale = window->scale;
    int left = (int)floorf((area->x - HOVER_DAMAGE_PADDING) * scale), top = (int)floorf((area->y - HOVER_DAMAGE_PADDING) * scale);
    int right = (int)ceilf((area->x + area->width + HOVER_DAMAGE_PADDING) * scale);
    int bottom = (int)ceilf((area->y + area->height + HOVER_DAMAGE_PADDING) * scale);
    if (right > left && bottom > top) pixman_region32_union_rect(&window->damage, &window->damage, left, top, (unsigned)(right - left), (unsigned)(bottom - top));
}

int toolkit_window_add_source(toolkit_window_t *window, const toolkit_source_t *source) {
    if (window->source_count >= TOOLKIT_SOURCE_LIMIT) return -1;
    window->sources[window->source_count++] = *source;
    return 0;
}

void toolkit_window_remove_source(toolkit_window_t *window, int descriptor) {
    for (int index = 0; index < window->source_count; index++)
        if (window->sources[index].descriptor == descriptor) window->sources[index--] = window->sources[--window->source_count];
}

/* Arms the one-shot timer for the delay the frame asked for, or disarms it. */
static void redraw_timer_arm(toolkit_window_t *window) {
    if (window->redraw_after < 0 && window->redraw_timer < 0) return;
    if (window->redraw_timer < 0) window->redraw_timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (window->redraw_timer < 0) return;
    int delay = window->redraw_after > 0 ? window->redraw_after : window->redraw_after == 0 ? 1 : 0;
    struct itimerspec timer = { .it_value = { delay / MILLISECONDS_PER_SECOND, delay % MILLISECONDS_PER_SECOND * NANOSECONDS_PER_MILLISECOND } };
    timerfd_settime(window->redraw_timer, 0, &timer, NULL);
}

void toolkit_redraw_after(toolkit_canvas_t *canvas, int milliseconds) {
    toolkit_window_t *window = canvas->window;
    if (milliseconds >= 0 && (window->redraw_after < 0 || milliseconds < window->redraw_after)) window->redraw_after = milliseconds;
}

void toolkit_pointer_position(const toolkit_canvas_t *canvas, float *x, float *y) {
    *x = canvas->window->input.pointer_x;
    *y = canvas->window->input.pointer_y;
}

/* What this frame changes (all of it, or the hover damage) and what this buffer must repaint: that plus its stale pixels. */
static void frame_regions(toolkit_window_t *window, const toolkit_buffer_t *buffer, pixman_region32_t *changed, pixman_region32_t *repaint) {
    pixman_region32_init(changed);
    pixman_region32_init(repaint);
    if (window->redraw_requested) pixman_region32_union_rect(changed, changed, 0, 0, (unsigned)window->width, (unsigned)window->height);
    else pixman_region32_intersect_rect(changed, &window->damage, 0, 0, (unsigned)window->width, (unsigned)window->height);
    pixman_region32_union(repaint, changed, &buffer->stale);
    pixman_region32_clear(&window->damage);
    window->redraw_requested = 0;
}

/* The other buffers miss this frame's changes; the compositor hears only about the changed rectangles. */
static void frame_damage_send(toolkit_window_t *window, toolkit_buffer_t *drawn, pixman_region32_t *changed) {
    for (int index = 0; index < TOOLKIT_BUFFER_COUNT; index++) {
        toolkit_buffer_t *slot = &window->buffers.buffers[index];
        if (slot == drawn) pixman_region32_clear(&slot->stale);
        else pixman_region32_union(&slot->stale, &slot->stale, changed);
    }
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(changed, &count);
    for (int index = 0; index < count; index++)
        wl_surface_damage_buffer(window->surface, boxes[index].x1, boxes[index].y1, boxes[index].x2 - boxes[index].x1, boxes[index].y2 - boxes[index].y1);
}

/* One frame: draw into a free buffer, clipped to what changed, attach, and ask to hear when the compositor shows it. */
static void window_draw(toolkit_window_t *window) {
    int resized = toolkit_buffers_resize(window, window->width, window->height);
    if (resized < 0) { window->closed = 1; return; }
    toolkit_buffer_t *buffer = toolkit_buffers_free_one(window);
    if (!buffer) return;   /* the release event wakes the loop again */
    float scale = effective_scale(window);
    if (scale != window->scale) pointer_rescale(window, scale);
    if (scale != window->scale || resized) window->redraw_requested = 1;
    window->scale = scale;
    pixman_region32_t changed, repaint;
    frame_regions(window, buffer, &changed, &repaint);
    toolkit_canvas_t canvas = { .image = buffer->image, .scale = scale, .width = (float)window->width / scale,
                                .height = (float)window->height / scale, .window = window, .repaint = &repaint };
    toolkit_canvas_clip(&canvas, NULL);
    pixman_image_composite32(PIXMAN_OP_CLEAR, buffer->image, NULL, buffer->image, 0, 0, 0, 0, 0, 0, window->width, window->height);
    window->redraw_after = -1;
    toolkit_interaction_frame_begin(&window->interaction);
    window->options.handlers.draw(&canvas, window->options.handlers.context);
    redraw_timer_arm(window);
    toolkit_canvas_clip(&canvas, NULL);
    if (window->toplevel && !window->options.fullscreen && !window->maximized) toolkit_window_edges(&canvas);
    toolkit_dropdown_list_draw(&canvas);
    toolkit_interaction_frame_end(window);
    input_region_apply(window);
    pixman_image_set_clip_region32(buffer->image, NULL);
    wl_surface_attach(window->surface, buffer->buffer, 0, 0);
    frame_damage_send(window, buffer, &changed);
    pixman_region32_fini(&changed);
    pixman_region32_fini(&repaint);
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
    /* The seat's listener must be in place before the next roundtrip, which delivers its capabilities. */
    if (window->seat && toolkit_input_initialize(window) < 0) return -1;
    wl_display_roundtrip(window->display);   /* the output's mode and the seat's capabilities */
    if (!window->compositor || !window->shm || !window->wm_base || (window->options.layer && !window->layer_shell)) {
        fprintf(stderr, "[toolkit] compositor globals missing\n");
        return -1;
    }
    xdg_wm_base_add_listener(window->wm_base, &wm_base_listener, window);
    return 0;
}

static void layer_create(toolkit_window_t *window) {
    window->layer = *window->options.layer;
    window->layer_surface = zwlr_layer_shell_v1_get_layer_surface(window->layer_shell, window->surface, NULL, (uint32_t)window->layer.kind,
                                                                  window->layer.name_space ? window->layer.name_space : "");
    zwlr_layer_surface_v1_add_listener(window->layer_surface, &layer_listener, window);
    layer_state_send(window);
}

static void toplevel_create(toolkit_window_t *window) {
    window->xdg_surface = xdg_wm_base_get_xdg_surface(window->wm_base, window->surface);
    xdg_surface_add_listener(window->xdg_surface, &xdg_surface_listener, window);
    window->toplevel = xdg_surface_get_toplevel(window->xdg_surface);
    xdg_toplevel_add_listener(window->toplevel, &toplevel_listener, window);
    xdg_toplevel_set_title(window->toplevel, window->title);
    if (window->options.app_id) xdg_toplevel_set_app_id(window->toplevel, window->options.app_id);
    if (window->options.fullscreen) xdg_toplevel_set_fullscreen(window->toplevel, NULL);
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
    window->speech.socket = -1;
    toolkit_window_set_voice(window, &(toolkit_voice_t){ DEFAULT_VOICE_LANGUAGE, DEFAULT_VOICE_VARIANT, 1.0f, 0 });
    window->redraw_timer = window->redraw_after = -1;
    pixman_region32_init(&window->damage);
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
    snprintf(window->title, sizeof(window->title), "%s", options->title ? options->title : "");
    if (options->layer) layer_create(window);
    else toplevel_create(window);
    wl_surface_commit(window->surface);
    return window;
}

enum { WAIT_DISPLAY, WAIT_REPEAT, WAIT_REDRAW, WAIT_FIXED_COUNT };

/* Matched by descriptor: a ready callback may remove sources (at most TOOLKIT_SOURCE_LIMIT, so the scan stays tiny). */
static void sources_dispatch(toolkit_window_t *window, const struct pollfd *ready, int count) {
    for (int index = 0; index < count; index++) {
        if (!(ready[index].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        for (int source = 0; source < window->source_count; source++) {
            if (window->sources[source].descriptor != ready[index].fd) continue;
            toolkit_source_t found = window->sources[source];
            found.ready(found.descriptor, found.context);
            window->redraw_requested = 1;
            break;
        }
    }
}

/* Sleeps until the compositor sends something, the held key repeats a timed redraw is due or a source is ready; no other wake-ups. */
static int window_wait(toolkit_window_t *window) {
    if (wl_display_prepare_read(window->display) != 0) return 0;
    wl_display_flush(window->display);
    struct pollfd waits[WAIT_FIXED_COUNT + TOOLKIT_SOURCE_LIMIT] = {
        [WAIT_DISPLAY] = { wl_display_get_fd(window->display), POLLIN, 0 },
        [WAIT_REPEAT] = { window->input.repeat_timer, POLLIN, 0 },
        [WAIT_REDRAW] = { window->redraw_timer, POLLIN, 0 },
    };
    for (int index = 0; index < window->source_count; index++) waits[WAIT_FIXED_COUNT + index] = (struct pollfd){ window->sources[index].descriptor, POLLIN, 0 };
    int count = window->source_count;
    if (poll(waits, (nfds_t)(WAIT_FIXED_COUNT + count), -1) < 0) { wl_display_cancel_read(window->display); return 0; }
    if (waits[WAIT_DISPLAY].revents & POLLIN) { if (wl_display_read_events(window->display) < 0) return -1; }
    else wl_display_cancel_read(window->display);
    if (wl_display_dispatch_pending(window->display) < 0) return -1;   /* a key release read with the expired repeat timer stops it first */
    if (waits[WAIT_REPEAT].revents & POLLIN) toolkit_input_repeat(window);
    uint64_t expirations;
    if ((waits[WAIT_REDRAW].revents & POLLIN) && read(window->redraw_timer, &expirations, sizeof(expirations)) > 0) window->redraw_requested = 1;
    sources_dispatch(window, &waits[WAIT_FIXED_COUNT], count);
    return 0;
}

int toolkit_window_run(toolkit_window_t *window) {
    while (!window->closed) {
        if (wl_display_dispatch_pending(window->display) < 0) return -1;
        int due = window->redraw_requested || pixman_region32_not_empty(&window->damage);
        if (due && window->configured && !window->frame_callback) window_draw(window);
        if (window_wait(window) < 0) return -1;
    }
    return 0;
}

void toolkit_window_close(toolkit_window_t *window) {
    window->closed = 1;
}

void toolkit_window_set_title(toolkit_window_t *window, const char *title) {
    if (strcmp(window->title, title) == 0) return;
    snprintf(window->title, sizeof(window->title), "%s", title);
    if (window->toplevel) xdg_toplevel_set_title(window->toplevel, window->title);
}

void toolkit_window_minimize(toolkit_window_t *window) {
    if (window->toplevel) xdg_toplevel_set_minimized(window->toplevel);
}

void toolkit_window_toggle_maximize(toolkit_window_t *window) {
    if (!window->toplevel) return;
    if (window->maximized) xdg_toplevel_unset_maximized(window->toplevel);
    else xdg_toplevel_set_maximized(window->toplevel);
}

int toolkit_window_maximized(const toolkit_window_t *window) {
    return window->maximized;
}

int toolkit_window_active(const toolkit_window_t *window) {
    return window->active;
}

void toolkit_window_move(toolkit_window_t *window) {
    if (!window->toplevel || !window->seat || window->moved_serial == window->input.button_serial) return;
    window->moved_serial = window->input.button_serial;
    xdg_toplevel_move(window->toplevel, window->seat, window->input.button_serial);
}

void toolkit_window_resize(toolkit_window_t *window, uint32_t edges) {
    if (!window->toplevel || !window->seat || window->moved_serial == window->input.button_serial) return;
    window->moved_serial = window->input.button_serial;
    xdg_toplevel_resize(window->toplevel, window->seat, window->input.button_serial, edges);
}

float toolkit_canvas_width(const toolkit_canvas_t *canvas) {
    return canvas->width;
}

float toolkit_canvas_height(const toolkit_canvas_t *canvas) {
    return canvas->height;
}

void toolkit_canvas_clip(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    canvas->clipped = area != NULL;
    if (!area) { pixman_image_set_clip_region32(canvas->image, canvas->repaint); return; }
    canvas->clip = *area;
    pixman_region32_t region;
    float scale = canvas->scale;
    pixman_region32_init_rect(&region, (int)lroundf(area->x * scale), (int)lroundf(area->y * scale),
                              (unsigned)lroundf(area->width * scale), (unsigned)lroundf(area->height * scale));
    if (canvas->repaint) pixman_region32_intersect(&region, &region, canvas->repaint);
    pixman_image_set_clip_region32(canvas->image, &region);
    pixman_region32_fini(&region);
}

toolkit_clip_t toolkit_clip_narrow(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    toolkit_clip_t saved = { canvas->clip, canvas->clipped };
    toolkit_rectangle_t narrowed = canvas->clipped ? toolkit_rectangle_intersection(area, &canvas->clip) : *area;
    toolkit_canvas_clip(canvas, &narrowed);
    return saved;
}

void toolkit_clip_restore(toolkit_canvas_t *canvas, const toolkit_clip_t *saved) {
    toolkit_canvas_clip(canvas, saved->clipped ? &saved->area : NULL);
}
