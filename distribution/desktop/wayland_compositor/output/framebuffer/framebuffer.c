/* distribution/desktop/wayland_compositor/output/framebuffer/framebuffer.c — /dev/fb0 through the Linux fbdev ioctls (docs/desktop/compositor.md#output). */
#include "compositor.h"
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define FRAMEBUFFER_PATH "/dev/fb0"

static pixman_image_t *scanout;   /* wraps the fbdev mapping */

/* fbdev has no flip event: the damaged part is copied out at once and the frame counts as shown one refresh later. */
static void framebuffer_present(compositor_t *compositor, pixman_region32_t *damage) {
    output_copy_to(compositor, scanout, damage);
    output_presented_after_refresh(compositor);
}

static const output_backend_t framebuffer_backend = { FRAMEBUFFER_PATH, framebuffer_present, NULL };

int framebuffer_output_initialize(compositor_t *compositor) {
    output_t *output = &compositor->output;
    int descriptor = open(FRAMEBUFFER_PATH, O_RDWR | O_CLOEXEC);
    if (descriptor < 0) { perror("[wayland] " FRAMEBUFFER_PATH); return -1; }
    struct fb_var_screeninfo variable;
    struct fb_fix_screeninfo fixed;
    if (ioctl(descriptor, FBIOGET_VSCREENINFO, &variable) < 0 || ioctl(descriptor, FBIOGET_FSCREENINFO, &fixed) < 0 ||
        variable.bits_per_pixel != 32) {
        fprintf(stderr, "[wayland] " FRAMEBUFFER_PATH " is not a 32-bit framebuffer\n");
        close(descriptor);
        return -1;
    }
    void *pixels = mmap(NULL, (size_t)fixed.line_length * variable.yres, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    close(descriptor);
    if (pixels == MAP_FAILED) { perror("[wayland] mmap " FRAMEBUFFER_PATH); return -1; }
    scanout = pixman_image_create_bits_no_clear(PIXMAN_x8r8g8b8, (int)variable.xres, (int)variable.yres, pixels, (int)fixed.line_length);
    if (!scanout) { munmap(pixels, (size_t)fixed.line_length * variable.yres); return -1; }
    output->width = variable.xres;
    output->height = variable.yres;
    output->backend = &framebuffer_backend;
    return 0;
}
