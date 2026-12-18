/* distribution/desktop/wayland_compositor/output.c — the screen: shadow image, damage-based repaint, wl_output. */
#include "compositor.h"
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define REFRESH_MILLISECONDS 16
#define BACKGROUND_COLOR     { 0x0200, 0x0600, 0x1800, 0xFFFF }   /* the splash background until the shell draws a wallpaper */

static void output_send_frame_callbacks(compositor_t *compositor) {
    uint32_t time = compositor_time_milliseconds();
    struct wl_resource *callback, *next;
    wl_resource_for_each_safe(callback, next, &compositor->frame_callbacks) {
        wl_callback_send_done(callback, time);
        wl_resource_destroy(callback);
    }
}

static int output_frame_timer_fired(void *data) {
    output_send_frame_callbacks(data);
    return 0;
}

static void output_compose(compositor_t *compositor) {
    output_t *output = &compositor->output;
    pixman_image_set_clip_region32(output->screen, &output->damage);
    pixman_color_t background_color = BACKGROUND_COLOR;
    pixman_image_t *background = pixman_image_create_solid_fill(&background_color);
    pixman_image_composite32(PIXMAN_OP_SRC, background, NULL, output->screen, 0, 0, 0, 0, 0, 0,
                             (int32_t)output->width, (int32_t)output->height);
    pixman_image_unref(background);
    window_t *window;
    wl_list_for_each_reverse(window, &compositor->windows, link)
        if (window->mapped) surface_composite(window->surface, output->screen, window->x, window->y);
    seat_draw_cursor(compositor);
    pixman_image_set_clip_region32(output->screen, NULL);
}

static void output_repaint(void *data) {
    compositor_t *compositor = data;
    output_t *output = &compositor->output;
    output->repaint_scheduled = 0;
    if (pixman_region32_not_empty(&output->damage)) {
        output_compose(compositor);
        pixman_image_set_clip_region32(output->scanout, &output->damage);
        pixman_image_composite32(PIXMAN_OP_SRC, output->screen, NULL, output->scanout, 0, 0, 0, 0, 0, 0,
                                 (int32_t)output->width, (int32_t)output->height);
        pixman_image_set_clip_region32(output->scanout, NULL);
        pixman_region32_clear(&output->damage);
    }
    if (!wl_list_empty(&compositor->frame_callbacks)) wl_event_source_timer_update(output->frame_timer, REFRESH_MILLISECONDS);
}

void output_schedule_repaint(compositor_t *compositor) {
    if (compositor->output.repaint_scheduled) return;
    compositor->output.repaint_scheduled = 1;
    wl_event_loop_add_idle(compositor->loop, output_repaint, compositor);
}

void output_damage_rectangle(compositor_t *compositor, const pixman_box32_t *box) {
    output_t *output = &compositor->output;
    pixman_region32_union_rect(&output->damage, &output->damage, box->x1, box->y1,
                               (uint32_t)(box->x2 - box->x1), (uint32_t)(box->y2 - box->y1));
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
    pixman_box32_t whole = { 0, 0, (int32_t)compositor->output.width, (int32_t)compositor->output.height };
    output_damage_rectangle(compositor, &whole);
}

static void output_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    compositor_t *compositor = data;
    struct wl_resource *resource = wl_resource_create(client, &wl_output_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, NULL, NULL, NULL);
    output_t *output = &compositor->output;
    wl_output_send_geometry(resource, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "OcarinaOs", "Framebuffer", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, (int32_t)output->width,
                        (int32_t)output->height, 60000);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(resource, 1);
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(resource);
}

/* Maps /dev/fb0 through the Linux fbdev ioctls; DRM/KMS output comes later (docs/desktop/compositor.md). */
static int output_map_framebuffer(output_t *output) {
    int descriptor = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (descriptor < 0) { perror("[wayland] /dev/fb0"); return -1; }
    struct fb_var_screeninfo variable;
    struct fb_fix_screeninfo fixed;
    if (ioctl(descriptor, FBIOGET_VSCREENINFO, &variable) < 0 || ioctl(descriptor, FBIOGET_FSCREENINFO, &fixed) < 0 ||
        variable.bits_per_pixel != 32) {
        fprintf(stderr, "[wayland] /dev/fb0 is not a 32-bit framebuffer\n");
        close(descriptor);
        return -1;
    }
    void *pixels = mmap(NULL, (size_t)fixed.line_length * variable.yres, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    close(descriptor);
    if (pixels == MAP_FAILED) { perror("[wayland] mmap /dev/fb0"); return -1; }
    output->framebuffer = pixels;
    output->width = variable.xres;
    output->height = variable.yres;
    output->stride_bytes = fixed.line_length;
    return 0;
}

int output_initialize(compositor_t *compositor) {
    output_t *output = &compositor->output;
    if (output_map_framebuffer(output) < 0) return -1;
    output->scanout = pixman_image_create_bits_no_clear(PIXMAN_x8r8g8b8, (int)output->width, (int)output->height,
                                                        output->framebuffer, (int)output->stride_bytes);
    output->screen = pixman_image_create_bits_no_clear(PIXMAN_x8r8g8b8, (int)output->width, (int)output->height, NULL, 0);
    if (!output->scanout || !output->screen) return -1;
    pixman_region32_init(&output->damage);
    output->frame_timer = wl_event_loop_add_timer(compositor->loop, output_frame_timer_fired, compositor);
    if (!output->frame_timer) return -1;
    if (!wl_global_create(compositor->display, &wl_output_interface, 4, compositor, output_bind)) return -1;
    output_damage_whole(compositor);
    fprintf(stderr, "[wayland] output %ux%u on /dev/fb0\n", output->width, output->height);
    return 0;
}
