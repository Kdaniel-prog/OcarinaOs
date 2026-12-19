/* distribution/desktop/wayland_compositor/output/output.c — the screen: shadow image, damage-based repaint, presentation, wl_output (docs/desktop/compositor.md#output). */
#include "compositor.h"
#include <signal.h>
#include <stdio.h>

#define REFRESH_MILLISECONDS 16
#define BACKGROUND_COLOR     { 0x0200, 0x0600, 0x1800, 0xFFFF }   /* the splash background until the shell draws a wallpaper */
#define OUTPUT_VERSION       4

static void output_send_frame_callbacks(compositor_t *compositor) {
    uint32_t time = compositor_time_milliseconds();
    struct wl_resource *callback, *next;
    wl_resource_for_each_safe(callback, next, &compositor->frame_callbacks) {
        wl_callback_send_done(callback, time);
        wl_resource_destroy(callback);
    }
}

void output_presented(compositor_t *compositor) {
    output_t *output = &compositor->output;
    output->presenting = 0;
    output->frames_presented++;
    output_send_frame_callbacks(compositor);
    if (pixman_region32_not_empty(&output->damage)) output_schedule_repaint(compositor);
}

/* A frame waiting for its refresh counts as shown now; otherwise only the frame callbacks were waiting. */
static int output_frame_timer_fired(void *data) {
    compositor_t *compositor = data;
    if (compositor->output.presenting) output_presented(compositor);
    else output_send_frame_callbacks(compositor);
    return 0;
}

void output_presented_after_refresh(compositor_t *compositor) {
    wl_event_source_timer_update(compositor->output.frame_timer, REFRESH_MILLISECONDS);
}

void output_copy_to(compositor_t *compositor, pixman_image_t *destination, pixman_region32_t *region) {
    output_t *output = &compositor->output;
    pixman_image_set_clip_region32(destination, region);
    pixman_image_composite32(PIXMAN_OP_SRC, output->screen, NULL, destination, 0, 0, 0, 0, 0, 0,
                             (int32_t)output->width, (int32_t)output->height);
    pixman_image_set_clip_region32(destination, NULL);
}

static void output_compose(compositor_t *compositor) {
    output_t *output = &compositor->output;
    pixman_image_set_clip_region32(output->screen, &output->damage);
    pixman_color_t background_color = BACKGROUND_COLOR;
    pixman_image_t *background = pixman_image_create_solid_fill(&background_color);
    pixman_image_composite32(PIXMAN_OP_SRC, background, NULL, output->screen, 0, 0, 0, 0, 0, 0,
                             (int32_t)output->width, (int32_t)output->height);
    pixman_image_unref(background);
    scene_compose(compositor, output->screen);
    seat_draw_cursor(compositor);
    pixman_image_set_clip_region32(output->screen, NULL);
}

static void output_repaint(void *data) {
    compositor_t *compositor = data;
    output_t *output = &compositor->output;
    output->repaint_scheduled = 0;
    if (output->presenting) return;   /* output_presented() repaints what came in meanwhile */
    if (pixman_region32_not_empty(&output->damage)) {
        output_compose(compositor);
        output->presenting = 1;
        wl_event_source_timer_update(output->frame_timer, 0);
        output->backend->present(compositor, &output->damage);
        pixman_region32_clear(&output->damage);
        return;
    }
    if (!wl_list_empty(&compositor->frame_callbacks)) wl_event_source_timer_update(output->frame_timer, REFRESH_MILLISECONDS);
}

void output_schedule_repaint(compositor_t *compositor) {
    if (compositor->output.repaint_scheduled) return;
    compositor->output.repaint_scheduled = 1;
    wl_event_loop_add_idle(compositor->loop, output_repaint, compositor);
}

void output_damage_box(compositor_t *compositor, const box_t *box) {
    output_t *output = &compositor->output;
    if (box->width <= 0 || box->height <= 0) return;
    pixman_region32_union_rect(&output->damage, &output->damage, box->x, box->y, (uint32_t)box->width, (uint32_t)box->height);
    pixman_region32_intersect_rect(&output->damage, &output->damage, 0, 0, output->width, output->height);
    output_schedule_repaint(compositor);
}

void output_damage_region(compositor_t *compositor, pixman_region32_t *region) {
    output_t *output = &compositor->output;
    pixman_region32_union(&output->damage, &output->damage, region);
    pixman_region32_intersect_rect(&output->damage, &output->damage, 0, 0, output->width, output->height);
    output_schedule_repaint(compositor);
}

void output_damage_whole(compositor_t *compositor) {
    box_t whole = { 0, 0, (int32_t)compositor->output.width, (int32_t)compositor->output.height };
    output_damage_box(compositor, &whole);
}

/* The backend shows the pointer when it can; switching either way redraws the pointer's box once. */
void output_cursor_update(compositor_t *compositor, int image_changed) {
    output_t *output = &compositor->output;
    int hardware = output->backend->cursor_update && output->backend->cursor_update(compositor, image_changed);
    if (hardware == output->hardware_cursor) return;
    output->hardware_cursor = hardware;
    box_t box = seat_cursor_box(compositor);
    output_damage_box(compositor, &box);
}

static void output_send_mode(struct wl_resource *resource, const output_t *output) {
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, (int32_t)output->width,
                        (int32_t)output->height, output->refresh_millihertz);
    if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(resource);
}

static void output_unbind(struct wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void output_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    compositor_t *compositor = data;
    struct wl_resource *resource = wl_resource_create(client, &wl_output_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, NULL, NULL, output_unbind);
    wl_list_insert(&compositor->output.resources, wl_resource_get_link(resource));
    wl_output_send_geometry(resource, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "OcarinaOs", "Display", WL_OUTPUT_TRANSFORM_NORMAL);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(resource, 1);
    output_send_mode(resource, &compositor->output);
}

static void output_announce(const output_t *output) {
    fprintf(stderr, "[wayland] output %ux%u on %s\n", output->width, output->height, output->backend->name);
}

static int output_screen_create(output_t *output) {
    pixman_image_t *screen = pixman_image_create_bits_no_clear(PIXMAN_x8r8g8b8, (int)output->width, (int)output->height, NULL, 0);
    if (!screen) return -1;
    if (output->screen) pixman_image_unref(output->screen);
    output->screen = screen;
    return 0;
}

/* A hot-plugged display with another mode: clients, layers and windows follow the new size. */
int output_resize(compositor_t *compositor, uint32_t width, uint32_t height) {
    output_t *output = &compositor->output;
    uint32_t old_width = output->width, old_height = output->height;
    output->width = width;
    output->height = height;
    if (output_screen_create(output) < 0) { output->width = old_width; output->height = old_height; return -1; }
    output_announce(output);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &output->resources) output_send_mode(resource, output);
    seat_output_resized(compositor);
    layer_shell_output_resized(compositor);
    windows_output_resized(compositor);
    output_damage_whole(compositor);
    return 0;
}

/* SIGUSR1 logs how many frames reached the screen, so a test can see that an idle desktop shows none. */
static int output_report_requested(int signal_number, void *data) {
    (void)signal_number;
    const compositor_t *compositor = data;
    fprintf(stderr, "[wayland] frames presented: %u\n", compositor->output.frames_presented);
    return 0;
}

/* KMS first, unless the card is only the firmware's scanout and /dev/fb0 does the same job without extra buffers. */
static int output_backend_initialize(compositor_t *compositor) {
    return kms_output_initialize(compositor, 0) == 0 || framebuffer_output_initialize(compositor) == 0 ||
           kms_output_initialize(compositor, 1) == 0 ? 0 : -1;
}

int output_initialize(compositor_t *compositor) {
    output_t *output = &compositor->output;
    pixman_region32_init(&output->damage);
    wl_list_init(&output->resources);
    output->refresh_millihertz = OUTPUT_DEFAULT_REFRESH_MILLIHERTZ;
    output->frame_timer = wl_event_loop_add_timer(compositor->loop, output_frame_timer_fired, compositor);
    if (!output->frame_timer || output_backend_initialize(compositor) < 0 || output_screen_create(output) < 0) return -1;
    output->usable = (box_t){ 0, 0, (int32_t)output->width, (int32_t)output->height };
    if (!wl_global_create(compositor->display, &wl_output_interface, OUTPUT_VERSION, compositor, output_bind)) return -1;
    if (!wl_event_loop_add_signal(compositor->loop, SIGUSR1, output_report_requested, compositor)) return -1;
    output_damage_whole(compositor);
    output_announce(output);
    return 0;
}
